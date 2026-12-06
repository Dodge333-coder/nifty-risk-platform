// Unit and scenario tests for the market-data port and the recorded synthetic
// source (TPLAT-032): recording parse (well-formed and malformed), a
// two-instrument recorded replay checked snapshot by snapshot, staleness
// boundaries, sequence gaps and regressions, crossed and locked books,
// zero/negative data, error values and latching, identity exhaustion, the
// canonical encodings, determinism (snapshot and digest compare), and source
// scans. Self-contained and offline; no external test framework.
//
// Usage: market_data_test <repository root>
// The repository root is used only to scan the market-data port and recorded
// source for ambient time, file and network I/O, randomness, and request
// issuance. All recordings are synthetic fixtures embedded here; the test
// writes no files. Checks are runtime code and are unaffected by NDEBUG
// (ADR-0002 decision 7).

#include <trading_platform/adapters/recorded_market_data.hpp>
#include <trading_platform/audit/sha256.hpp>
#include <trading_platform/domain/clock.hpp>
#include <trading_platform/domain/contracts.hpp>
#include <trading_platform/domain/primitives.hpp>
#include <trading_platform/market_data/market_data_port.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace ad = trading_platform::adapters;
namespace au = trading_platform::audit;
namespace d = trading_platform::domain;
namespace md = trading_platform::market_data;

namespace {

using E = md::MarketDataError;
using MT = d::MarketEventType;

// ---------------------------------------------------------------------------
// Compile-time properties
// ---------------------------------------------------------------------------

// Reported numeric values never move.
static_assert(static_cast<int>(E::INVALID_INSTRUMENT) == 0);
static_assert(static_cast<int>(E::SEQUENCE_REGRESSION) == 4);
static_assert(static_cast<int>(E::CLOCK_REGRESSION) == 6);
static_assert(static_cast<int>(E::ADAPTER_FAILED) == 7);
static_assert(static_cast<int>(E::RECORD_MALFORMED) == 11);
static_assert(md::market_data_error_count == 12);
static_assert(md::to_string(E::FUTURE_EVENT) == "FUTURE_EVENT");
static_assert(ad::market_data_encoding_version == 1);
static_assert(ad::market_event_record_tag == 1);
static_assert(ad::market_state_record_tag == 2);

constexpr bool market_data_errors_named()
{
    for (int v = 0; v < md::market_data_error_count; ++v) {
        if (md::to_string(static_cast<E>(v)) == "INVALID") {
            return false;
        }
    }
    return md::to_string(static_cast<E>(md::market_data_error_count)) == "INVALID";
}
static_assert(market_data_errors_named());

// The port is abstract and the source implements it; every port call and
// every source entry point is noexcept (failures are values).
static_assert(std::is_abstract_v<md::MarketDataPort>);
static_assert(std::is_base_of_v<md::MarketDataPort, ad::RecordedMarketDataAdapter>);
static_assert(noexcept(std::declval<md::MarketDataPort&>().subscribe(d::InstrumentId{1})));
static_assert(
    noexcept(std::declval<md::MarketDataPort&>().on_event(std::declval<const d::MarketEvent&>())));
static_assert(noexcept(std::declval<md::MarketDataPort&>().snapshot(d::InstrumentId{1})));
static_assert(noexcept(std::declval<ad::RecordedMarketDataAdapter&>().load(
    std::declval<std::span<const ad::RecordedTick>>())));
static_assert(noexcept(std::declval<ad::RecordedMarketDataAdapter&>().pump()));
static_assert(noexcept(std::declval<const ad::RecordedMarketDataAdapter&>().digest()));
// No construction without the factory.
static_assert(!std::is_default_constructible_v<ad::RecordedMarketDataAdapter>);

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
    return error ? std::string{md::to_string(*error)} : std::string{"accepted"};
}

void expect_error(const std::optional<E>& got, E want, std::string_view what)
{
    check(got == want, std::string{what} + ": expected " + std::string{md::to_string(want)} +
                           ", got " + describe(got));
}

void expect_accepted(const std::optional<E>& got, std::string_view what)
{
    check(!got.has_value(), std::string{what} + ": expected accepted, got " + describe(got));
}

void expect_snapshot_error(const md::MarketStateResult& got, E want, std::string_view what)
{
    const bool ok = !got.has_value() && got.error() == want;
    check(ok, std::string{what} + ": expected " + std::string{md::to_string(want)} + ", got " +
                  (got.has_value() ? std::string{"a snapshot"}
                                   : std::string{md::to_string(got.error())}));
}

void expect_pump(const ad::PumpResult& got, std::uint64_t applied, std::uint64_t dropped,
                 std::string_view what)
{
    if (!got.has_value()) {
        check(false,
              std::string{what} + ": pump failed with " + std::string{md::to_string(got.error())});
        return;
    }
    check(got.report() == ad::PumpReport{applied, dropped},
          std::string{what} + ": pump applied " + std::to_string(got.report().applied) +
              " dropped " + std::to_string(got.report().dropped) + ", expected " +
              std::to_string(applied) + "/" + std::to_string(dropped));
}

void expect_pump_error(const ad::PumpResult& got, E want, std::string_view what)
{
    const bool ok = !got.has_value() && got.error() == want;
    check(ok, std::string{what} + ": expected " + std::string{md::to_string(want)} + ", got " +
                  (got.has_value() ? std::string{"a report"}
                                   : std::string{md::to_string(got.error())}));
}

// ---------------------------------------------------------------------------
// Fixtures
// ---------------------------------------------------------------------------

const ad::RecordedMarketDataIdentity test_identity{d::ProducerId{7}, d::ContractId{1000},
                                                   d::SequenceNumber{1}};
constexpr std::int64_t ns_per_ms = 1'000'000;
const d::Duration five_ms{5 * ns_per_ms};

d::Price price_of(std::string_view text)
{
    const auto p = d::Price::parse(text);
    check(p.has_value(), "fixture price parses: " + std::string{text});
    return p ? *p : d::Price::from_units(0);
}

std::int64_t units_of(std::string_view text) { return price_of(text).units(); }

ad::RecordedMarketDataAdapter make_adapter(const d::Clock& clock, d::Duration max_staleness,
                                           ad::RecordedMarketDataIdentity identity = test_identity)
{
    auto adapter = ad::RecordedMarketDataAdapter::create(clock, identity, max_staleness);
    check(adapter.has_value(), "adapter created");
    if (!adapter) {
        std::fprintf(stderr, "FATAL: adapter could not be created\n");
        std::exit(1);
    }
    return std::move(*adapter);
}

ad::RecordedTick tick(std::uint64_t feed_sequence, std::uint64_t instrument, MT type,
                      std::string_view price, std::int64_t size, std::int64_t receive_ns)
{
    return ad::RecordedTick{d::InstrumentId{instrument},
                            type,
                            price_of(price),
                            d::Quantity{size},
                            d::Timestamp{receive_ns - 50},
                            d::Timestamp{receive_ns},
                            d::SequenceNumber{feed_sequence}};
}

// An event built outside the adapter (another producer), for on_event().
d::MarketEvent make_event(std::uint64_t id, std::uint64_t instrument, MT type,
                          std::string_view price, std::int64_t size, std::int64_t receive_ns,
                          std::uint64_t feed_sequence)
{
    const auto header = d::ContractHeader::create(d::ContractId{id}, d::ProducerId{99},
                                                  d::SequenceNumber{id}, d::Timestamp{receive_ns});
    const auto event = d::MarketEvent::create(
        header.value(), d::InstrumentId{instrument}, type, price_of(price), d::Quantity{size},
        d::Timestamp{receive_ns - 50}, d::Timestamp{receive_ns}, d::SequenceNumber{feed_sequence});
    return event.value();
}

struct Expected {
    std::optional<std::int64_t> price_units;
    std::int64_t age_ns;
    bool price_valid;
    bool in_sequence;
    bool not_crossed;
};

// Checks a snapshot taken at `now`; returns its header ID (0 if none).
std::uint64_t check_state(const md::MarketStateResult& got, std::uint64_t instrument,
                          d::Timestamp now, const Expected& want, const std::string& what)
{
    if (!got.has_value()) {
        check(false,
              what + ": expected a snapshot, got " + std::string{md::to_string(got.error())});
        return 0;
    }
    const d::MarketState& s = got.value();
    const std::optional<std::int64_t> price =
        s.last_valid_price() ? std::optional<std::int64_t>{s.last_valid_price()->units()}
                             : std::nullopt;
    check(s.instrument() == d::InstrumentId{instrument}, what + ": instrument");
    check(s.as_of() == now, what + ": as_of is the clock reading");
    check(s.header().produced_at() == now, what + ": produced_at is the clock reading");
    check(s.header().producer() == test_identity.producer, what + ": producer");
    check(s.age() == d::Duration{want.age_ns}, what + ": age " +
                                                   std::to_string(s.age().nanoseconds()) +
                                                   ", expected " + std::to_string(want.age_ns));
    check(price == want.price_units, what + ": last valid price");
    check(s.validity().price_valid == want.price_valid, what + ": price_valid");
    check(s.validity().in_sequence == want.in_sequence, what + ": in_sequence");
    check(s.validity().not_crossed == want.not_crossed, what + ": not_crossed");
    check(s.validity().all_valid() == (want.price_valid && want.in_sequence && want.not_crossed),
          what + ": all_valid");
    return s.header().id().value();
}

// Two subscribed instruments (101, 202) and one that is never subscribed (303).
constexpr std::string_view scenario_recording =
    "# TPLAT-032 synthetic fixture: two subscribed instruments, one not subscribed.\n"
    "# feed_sequence,instrument,type,price,size,exchange_ns,receive_ns\n"
    "1,101,BEST_BID,99.5000,10,1000000000,1000000100\n"
    "2,101,BEST_ASK,100.5000,12,1000000000,1000000200\n"
    "3,101,TRADE,100.0000,5,1000000300,1000000400\n"
    "1,303,TRADE,7.0000,1,1000000350,1000000400\n"
    "1,202,TRADE,50.2500,1,1000000500,1000000600\n"
    "\n"
    "4,101,TRADE,100.2500,3,1001000000,1001000100\n"
    "2,202,BEST_BID,50.0000,2,1001000000,1001000200\n"
    "3,202,BEST_ASK,50.5000,2,1001000000,1001000300\n";

std::vector<ad::RecordedTick> scenario_ticks()
{
    auto t = [](std::uint64_t seq, std::uint64_t instrument, MT type, std::string_view price,
                std::int64_t size, std::int64_t exchange_ns, std::int64_t receive_ns) {
        return ad::RecordedTick{d::InstrumentId{instrument},
                                type,
                                price_of(price),
                                d::Quantity{size},
                                d::Timestamp{exchange_ns},
                                d::Timestamp{receive_ns},
                                d::SequenceNumber{seq}};
    };
    return {
        t(1, 101, MT::BEST_BID, "99.5", 10, 1000000000, 1000000100),
        t(2, 101, MT::BEST_ASK, "100.5", 12, 1000000000, 1000000200),
        t(3, 101, MT::TRADE, "100", 5, 1000000300, 1000000400),
        t(1, 303, MT::TRADE, "7", 1, 1000000350, 1000000400),
        t(1, 202, MT::TRADE, "50.25", 1, 1000000500, 1000000600),
        t(4, 101, MT::TRADE, "100.25", 3, 1001000000, 1001000100),
        t(2, 202, MT::BEST_BID, "50", 2, 1001000000, 1001000200),
        t(3, 202, MT::BEST_ASK, "50.5", 2, 1001000000, 1001000300),
    };
}

// ---------------------------------------------------------------------------
// Recording parse
// ---------------------------------------------------------------------------

void test_parse()
{
    const auto parsed = ad::parse_recording(scenario_recording);
    check(parsed.has_value(), "scenario recording parses");
    if (parsed.has_value()) {
        check(parsed.ticks() == scenario_ticks(), "scenario ticks equal the expected ticks");
    }

    const auto empty = ad::parse_recording("");
    check(empty.has_value() && empty.ticks().empty(), "empty recording has no ticks");
    const auto comments = ad::parse_recording("# only\n\n# comments\n");
    check(comments.has_value() && comments.ticks().empty(), "comment-only recording");
    const auto no_final_newline = ad::parse_recording("1,101,TRADE,100,5,1,2");
    check(no_final_newline.has_value() && no_final_newline.ticks().size() == 1,
          "last line without a newline parses");

    // Signed fields accept a leading '-' and the full i64 range; values are
    // carried as received (validity is judged when applied).
    const auto signed_fields =
        ad::parse_recording("5,9,BEST_ASK,-1.5,-3,-9223372036854775808,9223372036854775807\n");
    check(signed_fields.has_value(), "signed fields parse");
    if (signed_fields.has_value() && signed_fields.ticks().size() == 1) {
        const ad::RecordedTick& t = signed_fields.ticks()[0];
        check(t.price == d::Price::from_units(-15'000) && t.size == d::Quantity{-3} &&
                  t.exchange_time == d::Timestamp{std::numeric_limits<std::int64_t>::min()} &&
                  t.receive_time == d::Timestamp{std::numeric_limits<std::int64_t>::max()} &&
                  t.type == MT::BEST_ASK && t.feed_sequence == d::SequenceNumber{5},
              "signed field values");
    }
    const auto max_ids =
        ad::parse_recording("18446744073709551615,18446744073709551615,TRADE,1,1,1,1\n");
    check(max_ids.has_value() && max_ids.ticks().size() == 1 &&
              max_ids.ticks()[0].feed_sequence ==
                  d::SequenceNumber{std::numeric_limits<std::uint64_t>::max()},
          "u64 maximum sequence and instrument parse");

    struct Malformed {
        std::string_view text;
        std::size_t line;
        std::string_view why;
    };
    const std::array<Malformed, 27> malformed{{
        {"\r\n1,101,TRADE,100,5,1,2\n", 1, "carriage return on an empty line"},
        {"# comment\r\n", 1, "carriage return in a comment"},
        {"1,101,TRADE,100,5,1,2\n\r", 2, "lone carriage return"},
        {"1,101,TRADE,100,5,1,2,3\n", 1, "eight fields"},
        {"1,101,TRADE,100,5,1\n", 1, "six fields"},
        {"1,101,TRADE,100,5,1,2,\n", 1, "trailing comma"},
        {"0,101,TRADE,100,5,1,2\n", 1, "zero feed sequence"},
        {"1,0,TRADE,100,5,1,2\n", 1, "zero instrument"},
        {"-1,101,TRADE,100,5,1,2\n", 1, "negative feed sequence"},
        {"18446744073709551616,101,TRADE,100,5,1,2\n", 1, "feed sequence overflow"},
        {"1,101,trade,100,5,1,2\n", 1, "lower-case type"},
        {"1,101,BID,100,5,1,2\n", 1, "unknown type"},
        {"1,101,TRADE,100.12345,5,1,2\n", 1, "five fractional digits"},
        {"1,101,TRADE,1e2,5,1,2\n", 1, "exponent price"},
        {"1,101,TRADE,,5,1,2\n", 1, "empty price"},
        {"1,101,TRADE,100,+5,1,2\n", 1, "plus sign"},
        {"1,101,TRADE,100, 5,1,2\n", 1, "leading space"},
        {"1,101,TRADE,100,5,1,2 \n", 1, "trailing space"},
        {"1,101,TRADE,100,5,0x1,2\n", 1, "hex time"},
        {"1,101,TRADE,100,5,1.5,2\n", 1, "fractional time"},
        {"1,101,TRADE,100,5,1,9223372036854775808\n", 1, "time overflow"},
        {"1,101,TRADE,100,5,1,-9223372036854775809\n", 1, "time underflow"},
        {"1,101,TRADE,100,5,1,2\r\n", 1, "carriage return"},
        {"# header\n\n1,101,TRADE,100,5,1,2\nbad\n", 4, "fourth line"},
        {"1,101,TRADE,100,5,1,2\n1,101,TRADE,100,5,1\n", 2, "second line"},
        {" # comment\n", 1, "comment not in the first column"},
        {"1;101;TRADE;100;5;1;2\n", 1, "wrong separator"},
    }};
    for (const Malformed& m : malformed) {
        const auto got = ad::parse_recording(m.text);
        check(!got.has_value() && got.failed_line() == m.line,
              "malformed recording rejected at line " + std::to_string(m.line) + ": " +
                  std::string{m.why});
    }
}

// ---------------------------------------------------------------------------
// Recorded replay scenario
// ---------------------------------------------------------------------------

void test_replay_scenario()
{
    d::ManualClock clock{d::Timestamp{1000000000}};
    auto adapter = make_adapter(clock, five_ms);
    expect_accepted(adapter.subscribe(d::InstrumentId{101}), "subscribe 101");
    expect_accepted(adapter.subscribe(d::InstrumentId{202}), "subscribe 202");
    const auto parsed = ad::parse_recording(scenario_recording);
    check(parsed.has_value(), "scenario parses");
    if (!parsed.has_value()) {
        return;
    }
    expect_accepted(adapter.load(parsed.ticks()), "load scenario");
    check(adapter.ticks_pending() == parsed.ticks().size(), "every tick pending");

    // IDs and sequences of produced contracts, tracked here from the counts.
    std::uint64_t next_id = test_identity.first_contract_id.value();
    auto consumed = [&](std::uint64_t n) { next_id += n; };
    auto expect_id = [&](std::uint64_t got, const std::string& what) {
        check(got == next_id, what + ": contract ID " + std::to_string(got) + ", expected " +
                                  std::to_string(next_id));
        consumed(1);
    };

    // Nothing is due before the first receive time.
    expect_pump(adapter.pump(), 0, 0, "pump before the first tick");
    expect_snapshot_error(adapter.snapshot(d::InstrumentId{101}), E::NO_DATA,
                          "snapshot before any data");

    // A: the first four ticks are due; 303 is dropped (not subscribed).
    const d::Timestamp a{1000000400};
    clock.set_time(a);
    expect_pump(adapter.pump(), 3, 1, "pump at A");
    consumed(4);
    expect_id(check_state(adapter.snapshot(d::InstrumentId{101}), 101, a,
                          {units_of("100"), 0, true, true, true}, "A 101"),
              "A 101");
    expect_snapshot_error(adapter.snapshot(d::InstrumentId{202}), E::NO_DATA, "A 202 no data yet");
    expect_snapshot_error(adapter.snapshot(d::InstrumentId{303}), E::NOT_SUBSCRIBED,
                          "A 303 not subscribed");

    // B: the rest is due.
    const d::Timestamp b{1001000300};
    clock.set_time(b);
    expect_pump(adapter.pump(), 4, 0, "pump at B");
    consumed(4);
    check(adapter.ticks_pending() == 0, "no tick pending after B");
    const std::int64_t last_101 = 1001000100;
    const std::int64_t last_202 = 1001000300;
    expect_id(
        check_state(adapter.snapshot(d::InstrumentId{101}), 101, b,
                    {units_of("100.25"), b.nanoseconds_since_epoch() - last_101, true, true, true},
                    "B 101"),
        "B 101");
    expect_id(
        check_state(adapter.snapshot(d::InstrumentId{202}), 202, b,
                    {units_of("50.25"), b.nanoseconds_since_epoch() - last_202, true, true, true},
                    "B 202"),
        "B 202");

    // C: 101 exactly at the staleness limit is still fresh.
    const d::Timestamp c{last_101 + five_ms.nanoseconds()};
    clock.set_time(c);
    expect_pump(adapter.pump(), 0, 0, "pump at C");
    expect_id(check_state(adapter.snapshot(d::InstrumentId{101}), 101, c,
                          {units_of("100.25"), five_ms.nanoseconds(), true, true, true}, "C 101"),
              "C 101");
    expect_id(
        check_state(adapter.snapshot(d::InstrumentId{202}), 202, c,
                    {units_of("50.25"), c.nanoseconds_since_epoch() - last_202, true, true, true},
                    "C 202"),
        "C 202");

    // D: one nanosecond later 101 is stale; its price is kept, not valid.
    const d::Timestamp dd{c.nanoseconds_since_epoch() + 1};
    clock.set_time(dd);
    expect_id(check_state(adapter.snapshot(d::InstrumentId{101}), 101, dd,
                          {units_of("100.25"), five_ms.nanoseconds() + 1, false, true, true},
                          "D 101 stale"),
              "D 101");
    expect_id(
        check_state(adapter.snapshot(d::InstrumentId{202}), 202, dd,
                    {units_of("50.25"), dd.nanoseconds_since_epoch() - last_202, true, true, true},
                    "D 202 fresh"),
        "D 202");

    // E: a fresh trade restores 101.
    const std::array<ad::RecordedTick, 1> fresh{
        tick(5, 101, MT::TRADE, "100.5", 1, dd.nanoseconds_since_epoch())};
    expect_accepted(adapter.load(fresh), "load fresh tick");
    expect_pump(adapter.pump(), 1, 0, "pump at E");
    consumed(1);
    expect_id(check_state(adapter.snapshot(d::InstrumentId{101}), 101, dd,
                          {units_of("100.5"), 0, true, true, true}, "E 101 fresh again"),
              "E 101");

    check(adapter.events_applied() == 8 && adapter.events_dropped() == 1, "event counters");
    check(!adapter.failed(), "adapter not failed after the scenario");
}

// ---------------------------------------------------------------------------
// Staleness
// ---------------------------------------------------------------------------

void test_staleness()
{
    const std::int64_t receive = 2'000'000'000;
    for (const std::int64_t limit : {std::int64_t{0}, std::int64_t{1}, five_ms.nanoseconds()}) {
        const std::string name = "limit " + std::to_string(limit) + " ns";
        d::ManualClock clock{d::Timestamp{receive}};
        auto adapter = make_adapter(clock, d::Duration{limit});
        check(adapter.max_staleness() == d::Duration{limit}, name + ": limit kept");
        expect_accepted(adapter.subscribe(d::InstrumentId{101}), name + ": subscribe");
        const std::array<ad::RecordedTick, 1> trade{tick(1, 101, MT::TRADE, "10", 1, receive)};
        expect_accepted(adapter.load(trade), name + ": load");
        expect_pump(adapter.pump(), 1, 0, name + ": pump");

        std::vector<std::int64_t> ages{0, limit, limit + 1, limit + 1000, limit + 60 * ns_per_ms};
        if (limit > 0) {
            ages.insert(ages.begin() + 1, limit - 1);
        }
        for (const std::int64_t age : ages) {
            const d::Timestamp now{receive + age};
            clock.set_time(now);
            const bool fresh = age <= limit;
            check_state(adapter.snapshot(d::InstrumentId{101}), 101, now,
                        {units_of("10"), age, fresh, true, true},
                        name + ", age " + std::to_string(age));
        }

        // New data restores freshness.
        const std::int64_t later = receive + limit + 60 * ns_per_ms;
        const std::array<ad::RecordedTick, 1> again{tick(2, 101, MT::TRADE, "11", 1, later)};
        expect_accepted(adapter.load(again), name + ": load again");
        expect_pump(adapter.pump(), 1, 0, name + ": pump again");
        check_state(adapter.snapshot(d::InstrumentId{101}), 101, d::Timestamp{later},
                    {units_of("11"), 0, true, true, true}, name + ": fresh again");
    }

    // A quote alone does not refresh the trade price, but it is new data:
    // the age follows the latest receive time of any applied event.
    d::ManualClock clock{d::Timestamp{receive}};
    auto adapter = make_adapter(clock, five_ms);
    expect_accepted(adapter.subscribe(d::InstrumentId{101}), "quote age: subscribe");
    const std::int64_t quote_time = receive + 4 * ns_per_ms;
    const std::array<ad::RecordedTick, 2> ticks{tick(1, 101, MT::TRADE, "10", 1, receive),
                                                tick(2, 101, MT::BEST_BID, "9", 1, quote_time)};
    expect_accepted(adapter.load(ticks), "quote age: load");
    const d::Timestamp now{receive + 7 * ns_per_ms};
    clock.set_time(now);
    expect_pump(adapter.pump(), 2, 0, "quote age: pump");
    check_state(adapter.snapshot(d::InstrumentId{101}), 101, now,
                {units_of("10"), now.nanoseconds_since_epoch() - quote_time, true, true, true},
                "quote age: age from the latest receive time");

    // An older receive time (with a newer sequence) does not make data look
    // older. load() refuses decreasing receive times, so this goes through
    // the port.
    expect_accepted(adapter.on_event(make_event(50, 101, MT::TRADE, "10.5", 1, receive, 3)),
                    "older receive: applied");
    check_state(adapter.snapshot(d::InstrumentId{101}), 101, now,
                {units_of("10.5"), now.nanoseconds_since_epoch() - quote_time, true, true, true},
                "older receive: age unchanged");

    // A negative limit is refused at creation.
    check(!ad::RecordedMarketDataAdapter::create(clock, test_identity, d::Duration{-1}),
          "negative staleness limit refused");
}

// ---------------------------------------------------------------------------
// Sequence gaps and regressions
// ---------------------------------------------------------------------------

void test_sequence_gaps()
{
    const std::int64_t now_ns = 3'000'000'000;
    d::ManualClock clock{d::Timestamp{now_ns}};
    auto adapter = make_adapter(clock, five_ms);
    md::MarketDataPort& port = adapter;
    expect_accepted(port.subscribe(d::InstrumentId{101}), "subscribe 101");
    expect_accepted(port.subscribe(d::InstrumentId{202}), "subscribe 202");
    const d::Timestamp now{now_ns};
    std::uint64_t id = 1;

    struct Step {
        std::uint64_t instrument;
        std::uint64_t feed_sequence;
        std::string_view price;
        std::optional<E> outcome;
        std::string_view price_after;
        bool in_sequence_after;
        std::string_view what;
    };
    const std::array<Step, 11> steps{{
        {101, 1, "10", std::nullopt, "10", true, "first event"},
        {101, 2, "11", std::nullopt, "11", true, "contiguous"},
        {101, 4, "12", std::nullopt, "12", false, "gap (3 missing) applied, out of sequence"},
        {101, 5, "13", std::nullopt, "13", true, "contiguous after gap restores"},
        {101, 5, "99", E::SEQUENCE_REGRESSION, "13", false, "duplicate dropped"},
        {101, 3, "98", E::SEQUENCE_REGRESSION, "13", false, "late event dropped"},
        {101, 7, "14", std::nullopt, "14", false, "gap after regression"},
        {101, 8, "15", std::nullopt, "15", true, "contiguous"},
        {202, 1000, "20", std::nullopt, "20", true, "other instrument: any first sequence"},
        {202, 1001, "21", std::nullopt, "21", true, "other instrument contiguous"},
        {101, 9, "16", std::nullopt, "16", true, "sequences are per instrument"},
    }};
    for (const Step& s : steps) {
        const auto event =
            make_event(id++, s.instrument, MT::TRADE, s.price, 1, now_ns, s.feed_sequence);
        const auto got = port.on_event(event);
        const std::string what = std::string{s.what} + " (instrument " +
                                 std::to_string(s.instrument) + ", seq " +
                                 std::to_string(s.feed_sequence) + ")";
        if (s.outcome) {
            expect_error(got, *s.outcome, what);
        } else {
            expect_accepted(got, what);
        }
        check_state(port.snapshot(d::InstrumentId{s.instrument}), s.instrument, now,
                    {units_of(s.price_after), 0, true, s.in_sequence_after, true}, what);
    }
    check(adapter.events_applied() == 9 && adapter.events_dropped() == 2, "gap counters");

    // Through the recorded path: a regression is dropped and counted.
    d::ManualClock clock2{d::Timestamp{now_ns}};
    auto recorded = make_adapter(clock2, five_ms);
    expect_accepted(recorded.subscribe(d::InstrumentId{101}), "recorded: subscribe");
    const std::array<ad::RecordedTick, 4> ticks{
        tick(1, 101, MT::TRADE, "10", 1, now_ns), tick(3, 101, MT::TRADE, "11", 1, now_ns),
        tick(2, 101, MT::TRADE, "12", 1, now_ns), tick(4, 101, MT::TRADE, "13", 1, now_ns)};
    expect_accepted(recorded.load(ticks), "recorded: load");
    expect_pump(recorded.pump(), 3, 1, "recorded: regression dropped");
    check_state(recorded.snapshot(d::InstrumentId{101}), 101, now,
                {units_of("13"), 0, true, true, true}, "recorded: contiguous 3 -> 4 in sequence");
}

// ---------------------------------------------------------------------------
// Crossed and locked books
// ---------------------------------------------------------------------------

void test_crossed_book()
{
    const std::int64_t now_ns = 4'000'000'000;
    const d::Timestamp now{now_ns};
    d::ManualClock clock{now};
    auto adapter = make_adapter(clock, five_ms);
    expect_accepted(adapter.subscribe(d::InstrumentId{101}), "subscribe");
    std::uint64_t seq = 1;
    auto send = [&](MT type, std::string_view price) {
        expect_accepted(adapter.on_event(make_event(seq, 101, type, price, 1, now_ns, seq)),
                        "event " + std::to_string(seq));
        ++seq;
    };
    auto expect_book = [&](std::optional<std::string_view> trade, bool price_valid,
                           bool not_crossed, const std::string& what) {
        check_state(adapter.snapshot(d::InstrumentId{101}), 101, now,
                    {trade ? std::optional<std::int64_t>{units_of(*trade)} : std::nullopt, 0,
                     price_valid, true, not_crossed},
                    what);
    };

    send(MT::BEST_BID, "100");
    expect_book(std::nullopt, false, true, "bid only: no trade price, not crossed");
    send(MT::BEST_ASK, "101");
    expect_book(std::nullopt, false, true, "bid < ask without a trade");
    send(MT::TRADE, "100.5");
    expect_book("100.5", true, true, "normal book");
    send(MT::BEST_ASK, "100");
    expect_book("100.5", true, false, "locked book (bid == ask) counts as crossed");
    send(MT::BEST_ASK, "99.9999");
    expect_book("100.5", true, false, "crossed book (bid > ask)");
    send(MT::BEST_ASK, "100.0001");
    expect_book("100.5", true, true, "uncrossed by one tick");
    send(MT::BEST_BID, "100.0001");
    expect_book("100.5", true, false, "bid moves up to the ask");
    send(MT::BEST_BID, "99");
    expect_book("100.5", true, true, "bid moves down");

    // Ask only.
    expect_accepted(adapter.subscribe(d::InstrumentId{202}), "subscribe 202");
    expect_accepted(adapter.on_event(make_event(900, 202, MT::BEST_ASK, "5", 1, now_ns, 1)),
                    "ask only");
    check_state(adapter.snapshot(d::InstrumentId{202}), 202, now,
                {std::nullopt, 0, false, true, true}, "ask only: not crossed");
}

// ---------------------------------------------------------------------------
// Zero and negative data
// ---------------------------------------------------------------------------

void test_invalid_data()
{
    const std::int64_t now_ns = 5'000'000'000;
    const d::Timestamp now{now_ns};
    struct Bad {
        std::string_view price;
        std::int64_t size;
        std::string_view why;
    };
    const std::array<Bad, 5> bad{{
        {"0", 1, "zero price"},
        {"-1", 1, "negative price"},
        {"10", 0, "zero size"},
        {"10", -1, "negative size"},
        {"-0.0001", -5, "negative price and size"},
    }};
    for (const MT type : {MT::TRADE, MT::BEST_BID, MT::BEST_ASK}) {
        for (const Bad& b : bad) {
            const std::string name =
                "type " + std::to_string(static_cast<int>(type)) + ", " + std::string{b.why};
            d::ManualClock clock{now};
            auto adapter = make_adapter(clock, five_ms);
            expect_accepted(adapter.subscribe(d::InstrumentId{101}), name + ": subscribe");
            const std::array<ad::RecordedTick, 4> ticks{
                tick(1, 101, MT::TRADE, "100", 1, now_ns),
                tick(2, 101, MT::BEST_BID, "99", 1, now_ns),
                tick(3, 101, MT::BEST_ASK, "101", 1, now_ns),
                ad::RecordedTick{d::InstrumentId{101}, type, price_of(b.price), d::Quantity{b.size},
                                 d::Timestamp{now_ns}, d::Timestamp{now_ns}, d::SequenceNumber{4}},
            };
            expect_accepted(adapter.load(ticks), name + ": load");
            // Bad data is applied (sequence advances) but flags the slot.
            expect_pump(adapter.pump(), 4, 0, name + ": pump");
            check_state(adapter.snapshot(d::InstrumentId{101}), 101, now,
                        {units_of("100"), 0, false, true, true},
                        name + ": price invalid, previous price kept, book unchanged");

            // Valid data of the same type resumes.
            const std::string_view good = type == MT::TRADE      ? "100.25"
                                          : type == MT::BEST_BID ? "99.5"
                                                                 : "100.5";
            const std::array<ad::RecordedTick, 1> resume{tick(5, 101, type, good, 1, now_ns)};
            expect_accepted(adapter.load(resume), name + ": load resume");
            expect_pump(adapter.pump(), 1, 0, name + ": pump resume");
            check_state(adapter.snapshot(d::InstrumentId{101}), 101, now,
                        {units_of(type == MT::TRADE ? "100.25" : "100"), 0, true, true, true},
                        name + ": valid again");
        }
    }

    // Valid data of another type does not clear a flagged slot.
    d::ManualClock clock{now};
    auto adapter = make_adapter(clock, five_ms);
    expect_accepted(adapter.subscribe(d::InstrumentId{101}), "other type: subscribe");
    const std::array<ad::RecordedTick, 3> ticks{tick(1, 101, MT::TRADE, "100", 1, now_ns),
                                                tick(2, 101, MT::BEST_BID, "0", 1, now_ns),
                                                tick(3, 101, MT::TRADE, "101", 1, now_ns)};
    expect_accepted(adapter.load(ticks), "other type: load");
    expect_pump(adapter.pump(), 3, 0, "other type: pump");
    check_state(adapter.snapshot(d::InstrumentId{101}), 101, now,
                {units_of("101"), 0, false, true, true}, "other type: bid still flagged");
}

// ---------------------------------------------------------------------------
// Errors
// ---------------------------------------------------------------------------

void test_errors()
{
    const std::int64_t now_ns = 6'000'000'000;
    const d::Timestamp now{now_ns};
    d::ManualClock clock{now};
    auto adapter = make_adapter(clock, five_ms);

    expect_error(adapter.subscribe(d::InstrumentId{0}), E::INVALID_INSTRUMENT, "subscribe zero");
    expect_accepted(adapter.subscribe(d::InstrumentId{101}), "subscribe");
    expect_error(adapter.subscribe(d::InstrumentId{101}), E::ALREADY_SUBSCRIBED, "subscribe twice");
    expect_snapshot_error(adapter.snapshot(d::InstrumentId{0}), E::INVALID_INSTRUMENT,
                          "snapshot zero");
    expect_snapshot_error(adapter.snapshot(d::InstrumentId{202}), E::NOT_SUBSCRIBED,
                          "snapshot unsubscribed");
    expect_snapshot_error(adapter.snapshot(d::InstrumentId{101}), E::NO_DATA,
                          "snapshot without data");

    expect_error(adapter.on_event(make_event(1, 202, MT::TRADE, "10", 1, now_ns, 1)),
                 E::NOT_SUBSCRIBED, "event for an unsubscribed instrument");
    expect_error(adapter.on_event(make_event(2, 101, MT::TRADE, "10", 1, now_ns + 1, 1)),
                 E::FUTURE_EVENT, "event received after the clock reading");
    expect_snapshot_error(adapter.snapshot(d::InstrumentId{101}), E::NO_DATA,
                          "refused events change nothing");
    const auto bad_type = d::MarketEvent::create(
        d::ContractHeader::create(d::ContractId{3}, d::ProducerId{99}, d::SequenceNumber{3}, now)
            .value(),
        d::InstrumentId{101}, static_cast<MT>(7), price_of("10"), d::Quantity{1}, now, now,
        d::SequenceNumber{1});
    expect_error(adapter.on_event(bad_type.value()), E::RECORD_MALFORMED, "unknown event type");
    expect_snapshot_error(adapter.snapshot(d::InstrumentId{101}), E::NO_DATA,
                          "unknown event type not applied");
    expect_accepted(adapter.on_event(make_event(4, 101, MT::TRADE, "10", 1, now_ns, 1)),
                    "valid event after refusals (sequence 1 still accepted)");
    check(adapter.events_applied() == 1 && adapter.events_dropped() == 3, "error counters");
    check(!adapter.failed(), "refusals do not latch");

    // load() validation: nothing is loaded on error.
    const std::array<ad::RecordedTick, 2> decreasing{tick(1, 101, MT::TRADE, "10", 1, now_ns),
                                                     tick(2, 101, MT::TRADE, "10", 1, now_ns - 1)};
    expect_error(adapter.load(decreasing), E::RECORD_MALFORMED, "receive times decrease");
    check(adapter.ticks_pending() == 0, "nothing loaded after a refused load");
    const std::array<ad::RecordedTick, 1> first{tick(1, 101, MT::TRADE, "10", 1, now_ns)};
    expect_accepted(adapter.load(first), "load one tick");
    const std::array<ad::RecordedTick, 1> earlier{tick(2, 101, MT::TRADE, "10", 1, now_ns - 1)};
    expect_error(adapter.load(earlier), E::RECORD_MALFORMED,
                 "receive time before an already loaded tick");
    const std::array<ad::RecordedTick, 1> zero_instrument{tick(2, 0, MT::TRADE, "10", 1, now_ns)};
    expect_error(adapter.load(zero_instrument), E::RECORD_MALFORMED, "zero instrument");
    const std::array<ad::RecordedTick, 1> zero_sequence{tick(0, 101, MT::TRADE, "10", 1, now_ns)};
    expect_error(adapter.load(zero_sequence), E::RECORD_MALFORMED, "zero feed sequence");
    std::array<ad::RecordedTick, 1> unknown_type{tick(2, 101, MT::TRADE, "10", 1, now_ns)};
    unknown_type[0].type = static_cast<MT>(3);
    expect_error(adapter.load(unknown_type), E::RECORD_MALFORMED, "unknown tick type");
    check(adapter.ticks_pending() == 1, "only the accepted tick is pending");
    expect_accepted(adapter.load(std::span<const ad::RecordedTick>{}), "empty load");

    // Age overflow is reported, not latched.
    d::ManualClock far{d::Timestamp{std::numeric_limits<std::int64_t>::max()}};
    auto overflow = make_adapter(far, five_ms);
    expect_accepted(overflow.subscribe(d::InstrumentId{101}), "overflow: subscribe");
    const d::Timestamp min_time{std::numeric_limits<std::int64_t>::min()};
    const auto old_event =
        d::MarketEvent::create(d::ContractHeader::create(d::ContractId{1}, d::ProducerId{99},
                                                         d::SequenceNumber{1}, min_time)
                                   .value(),
                               d::InstrumentId{101}, MT::TRADE, price_of("10"), d::Quantity{1},
                               min_time, min_time, d::SequenceNumber{1});
    expect_accepted(overflow.on_event(old_event.value()), "overflow: ancient event");
    expect_snapshot_error(overflow.snapshot(d::InstrumentId{101}), E::TIME_OVERFLOW,
                          "overflow: age does not fit");
    check(!overflow.failed(), "overflow: not latched");

    // Creation refuses invalid identities.
    const d::ContractId id{1};
    const d::SequenceNumber sq{1};
    check(!ad::RecordedMarketDataAdapter::create(clock, {d::ProducerId{0}, id, sq}, five_ms),
          "invalid producer refused");
    check(!ad::RecordedMarketDataAdapter::create(clock, {d::ProducerId{7}, d::ContractId{0}, sq},
                                                 five_ms),
          "invalid first contract ID refused");
    check(!ad::RecordedMarketDataAdapter::create(
              clock, {d::ProducerId{7}, id, d::SequenceNumber{0}}, five_ms),
          "invalid first sequence refused");
    check(ad::RecordedMarketDataAdapter::create(clock, test_identity, d::Duration{0}).has_value(),
          "zero staleness limit accepted");
}

// ---------------------------------------------------------------------------
// Clock regression and latching
// ---------------------------------------------------------------------------

void check_latched(ad::RecordedMarketDataAdapter& a, E cause, std::string_view what)
{
    const std::string name{what};
    check(a.failed() && a.failure() == cause,
          name + ": latched with " + std::string{md::to_string(cause)});
    expect_error(a.subscribe(d::InstrumentId{909}), E::ADAPTER_FAILED, name + ": subscribe");
    expect_error(a.on_event(make_event(77, 101, MT::TRADE, "10", 1, 0, 77)), E::ADAPTER_FAILED,
                 name + ": on_event");
    expect_snapshot_error(a.snapshot(d::InstrumentId{101}), E::ADAPTER_FAILED, name + ": snapshot");
    const std::array<ad::RecordedTick, 1> t{tick(78, 101, MT::TRADE, "10", 1, 0)};
    expect_error(a.load(t), E::ADAPTER_FAILED, name + ": load");
    expect_pump_error(a.pump(), E::ADAPTER_FAILED, name + ": pump");
}

void test_clock_regression()
{
    const std::int64_t t0 = 7'000'000'000;
    for (int path = 0; path < 3; ++path) {
        const std::string name = path == 0   ? "regression via snapshot"
                                 : path == 1 ? "regression via on_event"
                                             : "regression via pump";
        d::ManualClock clock{d::Timestamp{t0}};
        auto adapter = make_adapter(clock, five_ms);
        expect_accepted(adapter.subscribe(d::InstrumentId{101}), name + ": subscribe");
        expect_accepted(adapter.on_event(make_event(1, 101, MT::TRADE, "10", 1, t0, 1)),
                        name + ": event");
        // Equal readings are allowed.
        check(adapter.snapshot(d::InstrumentId{101}).has_value(), name + ": equal reading");
        clock.set_time(d::Timestamp{t0 - 1});
        if (path == 0) {
            expect_snapshot_error(adapter.snapshot(d::InstrumentId{101}), E::CLOCK_REGRESSION,
                                  name);
        } else if (path == 1) {
            expect_error(adapter.on_event(make_event(2, 101, MT::TRADE, "10", 1, t0 - 1, 2)),
                         E::CLOCK_REGRESSION, name);
        } else {
            expect_pump_error(adapter.pump(), E::CLOCK_REGRESSION, name);
        }
        clock.set_time(d::Timestamp{t0 + 1});
        check_latched(adapter, E::CLOCK_REGRESSION, name);
        check(adapter.latest_time() == d::Timestamp{t0}, name + ": latest time not moved back");
    }
}

// ---------------------------------------------------------------------------
// Identity exhaustion
// ---------------------------------------------------------------------------

void test_identity_exhaustion()
{
    const std::int64_t t0 = 8'000'000'000;
    const std::uint64_t max = std::numeric_limits<std::uint64_t>::max();
    // Contract IDs run out: two contracts fit.
    {
        d::ManualClock clock{d::Timestamp{t0}};
        auto adapter = make_adapter(
            clock, five_ms, {d::ProducerId{7}, d::ContractId{max - 1}, d::SequenceNumber{1}});
        expect_accepted(adapter.subscribe(d::InstrumentId{101}), "id: subscribe");
        const std::array<ad::RecordedTick, 1> t{tick(1, 101, MT::TRADE, "10", 1, t0)};
        expect_accepted(adapter.load(t), "id: load");
        expect_pump(adapter.pump(), 1, 0, "id: first contract");
        const auto s = adapter.snapshot(d::InstrumentId{101});
        check(s.has_value() && s.value().header().id() == d::ContractId{max},
              "id: second contract uses the last ID");
        expect_snapshot_error(adapter.snapshot(d::InstrumentId{101}), E::IDENTITY_EXHAUSTED,
                              "id: third contract");
        check_latched(adapter, E::IDENTITY_EXHAUSTED, "id exhausted");
    }
    // Sequences run out, through the pump.
    {
        d::ManualClock clock{d::Timestamp{t0}};
        auto adapter = make_adapter(clock, five_ms,
                                    {d::ProducerId{7}, d::ContractId{1}, d::SequenceNumber{max}});
        expect_accepted(adapter.subscribe(d::InstrumentId{101}), "seq: subscribe");
        const std::array<ad::RecordedTick, 2> t{tick(1, 101, MT::TRADE, "10", 1, t0),
                                                tick(2, 101, MT::TRADE, "11", 1, t0)};
        expect_accepted(adapter.load(t), "seq: load");
        expect_pump_error(adapter.pump(), E::IDENTITY_EXHAUSTED, "seq: second tick");
        check(adapter.events_applied() == 1, "seq: the first tick stays applied");
        check_latched(adapter, E::IDENTITY_EXHAUSTED, "seq exhausted");
    }
}

// ---------------------------------------------------------------------------
// Encodings and digest
// ---------------------------------------------------------------------------

void put_le(std::vector<std::uint8_t>& out, std::uint64_t v, int bytes)
{
    for (int i = 0; i < bytes; ++i) {
        out.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
    }
}

void put_signed(std::vector<std::uint8_t>& out, std::int64_t v)
{
    put_le(out, static_cast<std::uint64_t>(v), 8);
}

void test_encoding()
{
    const auto event = make_event(0x0102030405060708u, 0x1112131415161718u, MT::BEST_ASK,
                                  "-12.3456", -9, 0x2122232425262728, 0x3132333435363738u);
    std::vector<std::uint8_t> want;
    put_le(want, 1, 1);  // tag
    put_le(want, 1, 1);  // version
    put_le(want, 0x0102030405060708u, 8);
    put_le(want, 99, 8);
    put_le(want, 0x0102030405060708u, 8);
    put_signed(want, 0x2122232425262728);
    put_le(want, 0x1112131415161718u, 8);
    put_le(want, 2, 1);  // BEST_ASK
    put_signed(want, -123'456);
    put_signed(want, -9);
    put_signed(want, 0x2122232425262728 - 50);
    put_signed(want, 0x2122232425262728);
    put_le(want, 0x3132333435363738u, 8);
    std::vector<std::uint8_t> applied = want;
    applied.push_back(0);
    check(ad::encode_market_event(event, std::nullopt) == applied, "event encoding (applied)");
    check(applied.size() == 84, "event encoding is 84 bytes");
    std::vector<std::uint8_t> dropped = want;
    dropped.push_back(static_cast<std::uint8_t>(1 + static_cast<int>(E::SEQUENCE_REGRESSION)));
    check(ad::encode_market_event(event, E::SEQUENCE_REGRESSION) == dropped,
          "event encoding (outcome byte 1 + error)");

    const auto header = d::ContractHeader::create(d::ContractId{0x0A}, d::ProducerId{0x0B},
                                                  d::SequenceNumber{0x0C}, d::Timestamp{-2});
    const auto with_price =
        d::MarketState::create(header.value(), d::InstrumentId{0x0D}, price_of("1.5"),
                               d::Timestamp{0x0E}, d::Duration{0x0F}, {true, false, true});
    std::vector<std::uint8_t> state;
    put_le(state, 2, 1);
    put_le(state, 1, 1);
    put_le(state, 0x0A, 8);
    put_le(state, 0x0B, 8);
    put_le(state, 0x0C, 8);
    put_signed(state, -2);
    put_le(state, 0x0D, 8);
    put_le(state, 1, 1);
    put_signed(state, 15'000);
    put_signed(state, 0x0E);
    put_signed(state, 0x0F);
    put_le(state, 1, 1);
    put_le(state, 0, 1);
    put_le(state, 1, 1);
    check(ad::encode_market_state(with_price.value()) == state, "state encoding with a price");
    check(state.size() == 70, "state encoding with a price is 70 bytes");

    const auto no_price =
        d::MarketState::create(header.value(), d::InstrumentId{0x0D}, std::nullopt,
                               d::Timestamp{0x0E}, d::Duration{0x0F}, {false, true, false});
    std::vector<std::uint8_t> state2;
    put_le(state2, 2, 1);
    put_le(state2, 1, 1);
    put_le(state2, 0x0A, 8);
    put_le(state2, 0x0B, 8);
    put_le(state2, 0x0C, 8);
    put_signed(state2, -2);
    put_le(state2, 0x0D, 8);
    put_le(state2, 0, 1);
    put_signed(state2, 0x0E);
    put_signed(state2, 0x0F);
    put_le(state2, 0, 1);
    put_le(state2, 1, 1);
    put_le(state2, 0, 1);
    check(ad::encode_market_state(no_price.value()) == state2, "state encoding without a price");
}

void hash_prefixed(au::Sha256& hasher, const std::vector<std::uint8_t>& bytes)
{
    std::vector<std::uint8_t> prefix;
    put_le(prefix, bytes.size(), 4);
    hasher.update(std::span<const std::uint8_t>{prefix});
    hasher.update(std::span<const std::uint8_t>{bytes});
}

// The digest follows the documented rule: every dispatched event (with its
// outcome) and every snapshot, in call order, length-prefixed.
void test_digest_rule()
{
    const std::int64_t t0 = 9'000'000'000;
    d::ManualClock clock{d::Timestamp{t0}};
    auto adapter = make_adapter(clock, five_ms);
    const auto empty = au::Sha256{}.finish();
    check(adapter.digest() == empty, "fresh adapter digest is SHA-256 of nothing");
    check(adapter.digest() == adapter.digest(), "digest() does not consume state");

    expect_accepted(adapter.subscribe(d::InstrumentId{101}), "digest: subscribe");
    au::Sha256 expected;
    const auto e1 = make_event(1, 101, MT::TRADE, "10", 1, t0, 1);
    const auto e2 = make_event(2, 202, MT::TRADE, "10", 1, t0, 1);
    const auto e3 = make_event(3, 101, MT::TRADE, "11", 1, t0, 1);
    expect_accepted(adapter.on_event(e1), "digest: e1");
    hash_prefixed(expected, ad::encode_market_event(e1, std::nullopt));
    expect_error(adapter.on_event(e2), E::NOT_SUBSCRIBED, "digest: e2");
    hash_prefixed(expected, ad::encode_market_event(e2, E::NOT_SUBSCRIBED));
    const auto s1 = adapter.snapshot(d::InstrumentId{101});
    check(s1.has_value(), "digest: s1");
    if (s1.has_value()) {
        hash_prefixed(expected, ad::encode_market_state(s1.value()));
    }
    expect_error(adapter.on_event(e3), E::SEQUENCE_REGRESSION, "digest: e3");
    hash_prefixed(expected, ad::encode_market_event(e3, E::SEQUENCE_REGRESSION));
    // Refusals before dispatch (no data, unsubscribed snapshot) are not hashed.
    expect_snapshot_error(adapter.snapshot(d::InstrumentId{202}), E::NOT_SUBSCRIBED,
                          "digest: unsubscribed snapshot");
    check(adapter.digest() == expected.finish(), "digest follows the documented rule");

    // Pumped ticks become events with the adapter's next contract ID and
    // sequence and produced_at equal to their receive time.
    d::ManualClock clock2{d::Timestamp{t0}};
    auto pumped = make_adapter(clock2, five_ms);
    expect_accepted(pumped.subscribe(d::InstrumentId{101}), "pumped: subscribe");
    const std::array<ad::RecordedTick, 3> ticks{tick(1, 101, MT::TRADE, "10", 1, t0 - 20),
                                                tick(1, 202, MT::TRADE, "10", 1, t0 - 10),
                                                tick(2, 101, MT::BEST_BID, "9", 1, t0)};
    expect_accepted(pumped.load(ticks), "pumped: load");
    expect_pump(pumped.pump(), 2, 1, "pumped: pump");
    au::Sha256 expected_pumped;
    std::uint64_t id = test_identity.first_contract_id.value();
    std::uint64_t seq = test_identity.first_sequence.value();
    for (const ad::RecordedTick& t : ticks) {
        const auto header = d::ContractHeader::create(d::ContractId{id++}, test_identity.producer,
                                                      d::SequenceNumber{seq++}, t.receive_time);
        const auto event =
            d::MarketEvent::create(header.value(), t.instrument, t.type, t.price, t.size,
                                   t.exchange_time, t.receive_time, t.feed_sequence);
        const std::optional<E> outcome = t.instrument == d::InstrumentId{202}
                                             ? std::optional<E>{E::NOT_SUBSCRIBED}
                                             : std::nullopt;
        hash_prefixed(expected_pumped, ad::encode_market_event(event.value(), outcome));
    }
    check(pumped.digest() == expected_pumped.finish(),
          "pumped events carry the adapter identity and their receive time");
}

struct RunOutput {
    std::vector<std::string> log;
    std::optional<d::Sha256Digest> digest;

    friend bool operator==(const RunOutput&, const RunOutput&) = default;
};

std::string hex(const std::vector<std::uint8_t>& bytes)
{
    static constexpr char digits[] = "0123456789abcdef";
    std::string out;
    for (const std::uint8_t b : bytes) {
        out.push_back(digits[b >> 4]);
        out.push_back(digits[b & 0x0F]);
    }
    return out;
}

RunOutput run_recording(std::string_view text, std::span<const std::int64_t> checkpoints)
{
    RunOutput out;
    d::ManualClock clock{d::Timestamp{checkpoints.front()}};
    auto adapter = make_adapter(clock, five_ms);
    for (const std::uint64_t i : {101u, 202u}) {
        expect_accepted(adapter.subscribe(d::InstrumentId{i}), "run: subscribe");
    }
    const auto parsed = ad::parse_recording(text);
    check(parsed.has_value(), "run: recording parses");
    if (!parsed.has_value()) {
        return out;
    }
    expect_accepted(adapter.load(parsed.ticks()), "run: load");
    for (const std::int64_t at : checkpoints) {
        clock.set_time(d::Timestamp{at});
        const auto pumped = adapter.pump();
        out.log.push_back(pumped.has_value() ? "pump " + std::to_string(pumped.report().applied) +
                                                   "/" + std::to_string(pumped.report().dropped)
                                             : std::string{md::to_string(pumped.error())});
        for (const std::uint64_t i : {101u, 202u, 303u}) {
            const auto s = adapter.snapshot(d::InstrumentId{i});
            out.log.push_back(s.has_value() ? hex(ad::encode_market_state(s.value()))
                                            : std::string{md::to_string(s.error())});
        }
    }
    out.digest = adapter.digest();
    return out;
}

void test_determinism()
{
    const std::array<std::int64_t, 5> checkpoints{1000000000, 1000000400, 1001000300, 1006000100,
                                                  1006000101};
    const RunOutput first = run_recording(scenario_recording, checkpoints);
    const RunOutput second_run = run_recording(scenario_recording, checkpoints);
    check(first.digest.has_value() && !first.digest->is_zero(), "run digest present");
    check(first.log.size() == checkpoints.size() * 4, "run log complete");
    check(first == second_run, "identical recordings give identical snapshots and digests");

    // A one-unit price change changes the digest.
    std::string changed{scenario_recording};
    const auto pos = changed.find("100.2500");
    check(pos != std::string::npos, "price to change found");
    changed.replace(pos, 8, "100.2501");
    const RunOutput price_changed = run_recording(changed, checkpoints);
    check(price_changed.digest != first.digest, "a changed price changes the digest");

    // Polling at a different time changes the digest (age is part of it).
    std::array<std::int64_t, 5> shifted = checkpoints;
    shifted[3] += 1;
    const RunOutput time_changed = run_recording(scenario_recording, shifted);
    check(time_changed.digest != first.digest, "a changed poll time changes the digest");

    // Splitting the recording across loads does not change anything.
    const auto parsed = ad::parse_recording(scenario_recording);
    if (parsed.has_value()) {
        d::ManualClock c1{d::Timestamp{checkpoints.front()}};
        d::ManualClock c2{d::Timestamp{checkpoints.front()}};
        auto whole = make_adapter(c1, five_ms);
        auto split = make_adapter(c2, five_ms);
        for (auto* a : {&whole, &split}) {
            expect_accepted(a->subscribe(d::InstrumentId{101}), "split: subscribe");
        }
        const std::span<const ad::RecordedTick> all{parsed.ticks()};
        expect_accepted(whole.load(all), "split: whole load");
        expect_accepted(split.load(all.first(3)), "split: first part");
        expect_accepted(split.load(all.subspan(3)), "split: second part");
        c1.set_time(d::Timestamp{checkpoints.back()});
        c2.set_time(d::Timestamp{checkpoints.back()});
        check(whole.pump().has_value() && split.pump().has_value(), "split: pumps");
        const auto s1 = whole.snapshot(d::InstrumentId{101});
        const auto s2 = split.snapshot(d::InstrumentId{101});
        check(s1.has_value() && s2.has_value() && s1.value() == s2.value(), "split: same snapshot");
        check(whole.digest() == split.digest(), "split: same digest");
    }
}

// ---------------------------------------------------------------------------
// Source scans
// ---------------------------------------------------------------------------

constexpr std::array<std::string_view, 46> banned_tokens{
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
    "SystemClock",
    // File and network I/O and environment.
    "<windows.h>",
    "<fstream>",
    "<iostream>",
    "<cstdio>",
    "<stdio.h>",
    "<filesystem>",
    "<io.h>",
    "<unistd.h>",
    "<winsock",
    "<sys/socket.h>",
    "<netinet/",
    "<arpa/inet.h>",
    "WSAStartup",
    "getaddrinfo",
    "<asio",
    "<boost/",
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
    // Debug-only checks (runtime checks are required).
    "<cassert>",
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

void scan_file(const std::filesystem::path& file)
{
    const std::string text = read_text(file);
    for (const std::string& token : banned_tokens_in(text)) {
        check(false, "banned token '" + token + "' in " + file.string());
    }
    // Market data never issues or carries execution authority (INV-01, R2).
    for (const std::string_view token :
         {"ExecutionRequestIssuer", "ExecutionIssuanceKey", "::issue(", "ExecutionRequest"}) {
        check(text.find(token) == std::string::npos,
              "no execution token '" + std::string{token} + "' in " + file.string());
    }
    // Includes: the standard library, trading_platform/domain and market_data,
    // the SHA-256 header, and the source's own header only.
    std::istringstream lines{text};
    std::string line;
    while (std::getline(lines, line)) {
        if (line.rfind("#include <trading_platform/", 0) == 0) {
            const bool allowed =
                line.rfind("#include <trading_platform/domain/", 0) == 0 ||
                line.rfind("#include <trading_platform/market_data/", 0) == 0 ||
                line.rfind("#include <trading_platform/audit/sha256.hpp>", 0) == 0 ||
                line.rfind("#include <trading_platform/adapters/recorded_market_data.hpp>", 0) == 0;
            check(allowed, "allowed include in " + file.string() + ": " + line);
        } else if (line.rfind("#include \"", 0) == 0) {
            check(false, "no quoted include in " + file.string() + ": " + line);
        }
    }
}

void test_source_scan(const std::filesystem::path& root)
{
    const auto inc = root / "include" / "trading_platform";
    std::vector<std::filesystem::path> files{inc / "adapters" / "recorded_market_data.hpp"};
    for (const auto& dir : {inc / "market_data", root / "src" / "adapter_recorded_market_data",
                            root / "src" / "market_data_api"}) {
        std::error_code ec;
        check(std::filesystem::is_directory(dir, ec), "directory exists: " + dir.string());
        for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end;
             it.increment(ec)) {
            const auto ext = it->path().extension();
            if (it->is_regular_file() && (ext == ".hpp" || ext == ".cpp")) {
                files.push_back(it->path());
            }
        }
        check(!ec, "directory scanned without error: " + dir.string());
    }
    check(files.size() == 3, "port header, source header, and source implementation scanned");
    for (const auto& file : files) {
        scan_file(file);
    }

    // The port depends on domain contracts only: no clock, audit, adapter,
    // execution, or RMS header.
    const std::string port = read_text(inc / "market_data" / "market_data_port.hpp");
    for (const std::string_view dep :
         {"trading_platform/audit", "trading_platform/adapters", "trading_platform/execution",
          "trading_platform/rms", "trading_platform/domain/clock.hpp"}) {
        check(port.find(dep) == std::string::npos,
              "market-data port does not include " + std::string{dep});
    }

    // Positive controls: the scan finds file I/O and the wall clock.
    check(!banned_tokens_in(read_text(root / "src" / "adapter_file_journal" / "file_journal.cpp"))
               .empty(),
          "scan detects file I/O in the file adapter (positive control)");
    check(!banned_tokens_in(read_text(inc / "adapters" / "system_clock.hpp")).empty(),
          "scan detects the wall-clock adapter (positive control)");
    check(!banned_tokens_in("#include <winsock2.h>").empty() &&
              !banned_tokens_in("std::mt19937 g;").empty(),
          "scan detects sockets and randomness (positive control)");
}

}  // namespace

int main(int argc, char** argv)
{
    if (argc != 2) {
        std::fprintf(stderr, "usage: market_data_test <repository root>\n");
        return 2;
    }
    const std::filesystem::path root{argv[1]};

    test_parse();
    test_replay_scenario();
    test_staleness();
    test_sequence_gaps();
    test_crossed_book();
    test_invalid_data();
    test_errors();
    test_clock_regression();
    test_identity_exhaustion();
    test_encoding();
    test_digest_rule();
    test_determinism();
    test_source_scan(root);

#ifdef NDEBUG
    const bool ndebug_defined = true;
#else
    const bool ndebug_defined = false;
#endif
    std::printf("market_data_test: %d checks, %d failures (NDEBUG %s)\n", g_checks, g_failures,
                ndebug_defined ? "defined" : "not defined");
    return g_failures == 0 ? 0 : 1;
}
