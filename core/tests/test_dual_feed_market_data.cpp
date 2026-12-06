// Tests for the dual-feed market-data merge (TPLAT-086; ADR-0004 Addendum 2,
// A2-3; Gate 0 rulings 1-6): configuration checks; first arrival per
// instrument and event type with confirmations, leads, and repeats; a late
// value never reverts the book (the remembered-value window, its expiry, and
// its depth, with unconfirmed values counted when forgotten); invalid values;
// trade disagreements (quotes never compared); freshness per feed, unchanged
// reports, and gaps; the failover switch off and on; direct events; the port
// rules (subscription, future events, staleness at the limit and one
// nanosecond past it, crossed and locked books); latches (clock regression,
// contract identity and sequence exhaustion); the statistics (lead histogram,
// p50 and p90, the mean, silence); sinks (routing, an unknown feed ignored,
// addresses kept when the merge moves); an end-to-end flow with the DhanHQ and
// XTS adapters, each driven by an in-memory mock transport and reporting
// through the merge's sinks, whose own digests do not depend on the sinks;
// digest determinism and layout; and source scans (no network, ambient time,
// I/O, threads, randomness, assert, or adapter include; the target links
// domain_contracts, market_data_api, and audit_api only).
// Self-contained and offline; no external test framework.
//
// Usage: dual_feed_market_data_test <repository root>
// The repository root is used only to read the merge sources. Time comes only
// from a ManualClock; no test opens a socket or resolves a name; every
// instrument, venue key, and price is synthetic. The test writes no files.
// Checks are runtime code and are unaffected by NDEBUG (ADR-0002 decision 7).

#include <trading_platform/adapters/dhan_feed_transport_port.hpp>
#include <trading_platform/adapters/dhan_market_data_adapter.hpp>
#include <trading_platform/adapters/socketio_transport_port.hpp>
#include <trading_platform/adapters/xts_market_data_adapter.hpp>
#include <trading_platform/audit/sha256.hpp>
#include <trading_platform/domain/clock.hpp>
#include <trading_platform/domain/contracts.hpp>
#include <trading_platform/domain/primitives.hpp>
#include <trading_platform/market_data/market_data_port.hpp>
#include <trading_platform/market_data_merge/dual_feed_market_data.hpp>

#include <bit>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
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
namespace d = trading_platform::domain;
namespace md = trading_platform::market_data;
namespace mm = trading_platform::market_data_merge;

namespace {

using ME = md::MarketDataError;
using T = d::MarketEventType;
using FD = mm::Feed;
using DE = mm::DualFeedError;

// ---------------------------------------------------------------------------
// Compile-time properties
// ---------------------------------------------------------------------------

// Reported numeric values never move.
static_assert(static_cast<int>(FD::PRIMARY) == 0 && static_cast<int>(FD::SECONDARY) == 1);
static_assert(mm::feed_count == 2);
static_assert(static_cast<int>(DE::CONFIG_IDENTITY_INVALID) == 0 &&
              static_cast<int>(DE::CONFIG_STALENESS_INVALID) == 1 &&
              static_cast<int>(DE::CONFIG_RECENT_INVALID) == 2 &&
              static_cast<int>(DE::CONFIG_WINDOW_INVALID) == 3 &&
              static_cast<int>(DE::CONFIG_BUCKETS_INVALID) == 4 &&
              static_cast<int>(DE::RESOURCE_EXHAUSTED) == 5);
static_assert(mm::dual_feed_error_count == 6);
static_assert(mm::to_string(FD::PRIMARY) == "PRIMARY" &&
              mm::to_string(FD::SECONDARY) == "SECONDARY" &&
              mm::to_string(static_cast<FD>(2)) == "INVALID");
static_assert(mm::to_string(static_cast<DE>(mm::dual_feed_error_count)) == "INVALID");
static_assert(mm::max_dual_feed_recent_values == 16 && mm::max_dual_feed_lead_buckets == 32 &&
              mm::max_dual_feed_match_window_ns == 60'000'000'000);

// The merge is a market-data port; every entry point is noexcept; it moves
// but does not copy.
static_assert(std::is_base_of_v<md::MarketDataPort, mm::DualFeedMarketData>);
static_assert(std::is_final_v<mm::DualFeedMarketData>);
static_assert(!std::is_default_constructible_v<mm::DualFeedMarketData>);
static_assert(!std::is_copy_constructible_v<mm::DualFeedMarketData>);
static_assert(std::is_nothrow_move_constructible_v<mm::DualFeedMarketData>);
static_assert(noexcept(mm::DualFeedMarketData::create(std::declval<mm::DualFeedConfig>(),
                                                      std::declval<const d::Clock&>())));
static_assert(noexcept(std::declval<mm::DualFeedMarketData&>().sink(FD::PRIMARY)));
static_assert(noexcept(std::declval<mm::DualFeedMarketData&>().feed_fresh(
    FD::PRIMARY, std::declval<d::InstrumentId>())));

// The sink is an abstract observer whose calls cannot throw or refuse.
static_assert(std::is_abstract_v<md::MarketEventSink>);
static_assert(noexcept(
    std::declval<md::MarketEventSink&>().on_applied(std::declval<const d::MarketEvent&>())));
static_assert(noexcept(std::declval<md::MarketEventSink&>().on_unchanged(
    std::declval<d::InstrumentId>(), std::declval<d::Timestamp>())));
static_assert(noexcept(std::declval<md::MarketEventSink&>().on_gap()));
static_assert(std::is_void_v<decltype(std::declval<md::MarketEventSink&>().on_applied(
                  std::declval<const d::MarketEvent&>()))>);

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

std::string read_text(const std::filesystem::path& file)
{
    std::ifstream in(file, std::ios::binary);
    check(static_cast<bool>(in), "open " + file.string());
    std::ostringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
}

// ---------------------------------------------------------------------------
// Fixtures (synthetic instruments and prices only)
// ---------------------------------------------------------------------------

constexpr std::int64_t base_ns = 1'790'000'000'000'000'000;
constexpr std::int64_t ms = 1'000'000;
constexpr std::int64_t second_ns = 1'000'000'000;
constexpr std::int64_t staleness_ns = 2 * second_ns;
constexpr std::int64_t window_ns = 2 * second_ns;
constexpr std::uint64_t producer = 13;
constexpr std::uint64_t first_contract = 900;
constexpr std::uint64_t first_sequence = 400;
constexpr std::uint64_t inst_a = 11;
constexpr std::uint64_t inst_b = 22;
constexpr std::uint64_t inst_x = 99;  // Never subscribed.

d::Timestamp t_at(std::int64_t offset) { return d::Timestamp{base_ns + offset}; }

std::vector<d::Duration> bounds_ms(std::initializer_list<std::int64_t> values)
{
    std::vector<d::Duration> out;
    for (const std::int64_t v : values) {
        out.emplace_back(v * ms);
    }
    return out;
}

mm::DualFeedConfig make_config(bool failover = false, std::size_t recent = 8)
{
    return mm::DualFeedConfig{d::ProducerId{producer},
                              d::ContractId{first_contract},
                              d::SequenceNumber{first_sequence},
                              d::Duration{staleness_ns},
                              failover,
                              recent,
                              d::Duration{window_ns},
                              bounds_ms({1, 5, 10})};
}

mm::DualFeedMarketData make_merge(const d::Clock& clock, mm::DualFeedConfig config)
{
    auto created = mm::DualFeedMarketData::create(std::move(config), clock);
    if (!created.has_value()) {
        std::fprintf(stderr, "FATAL: fixture merge refused: %.*s\n",
                     static_cast<int>(mm::to_string(created.error()).size()),
                     mm::to_string(created.error()).data());
        std::abort();
    }
    return std::move(created.value());
}

// A source observation as an adapter would report it. The header and feed
// sequence are the source's own and never matter to the merge.
d::MarketEvent ev(T type, std::int64_t units, std::int64_t size, std::int64_t receive,
                  std::int64_t exchange = 0, std::uint64_t instrument = inst_a)
{
    static std::uint64_t serial = 1;
    const auto header = d::ContractHeader::create(d::ContractId{serial}, d::ProducerId{77},
                                                  d::SequenceNumber{serial}, t_at(receive));
    ++serial;
    const auto event = d::MarketEvent::create(
        header.value(), d::InstrumentId{instrument}, type, d::Price::from_units(units),
        d::Quantity{size}, t_at(exchange), t_at(receive), d::SequenceNumber{serial});
    return event.value();
}

// A clock and a merge with A and B subscribed. Not movable (the merge keeps
// a pointer to the clock).
struct Rig {
    explicit Rig(mm::DualFeedConfig config = make_config())
        : clock{t_at(0)}, m{make_merge(clock, std::move(config))}
    {
        check(!m.subscribe(d::InstrumentId{inst_a}) && !m.subscribe(d::InstrumentId{inst_b}),
              "rig: subscribe");
    }
    Rig(const Rig&) = delete;
    Rig& operator=(const Rig&) = delete;

    void at(std::int64_t offset) { clock.set_time(t_at(offset)); }
    // Reports an observation received now.
    void p(T type, std::int64_t units, std::int64_t size = 10, std::int64_t exchange = 0,
           std::uint64_t instrument = inst_a)
    {
        m.sink(FD::PRIMARY)
            .on_applied(ev(type, units, size, clock.now().nanoseconds_since_epoch() - base_ns,
                           exchange, instrument));
    }
    void s(T type, std::int64_t units, std::int64_t size = 10, std::int64_t exchange = 0,
           std::uint64_t instrument = inst_a)
    {
        m.sink(FD::SECONDARY)
            .on_applied(ev(type, units, size, clock.now().nanoseconds_since_epoch() - base_ns,
                           exchange, instrument));
    }
    // A full book from one feed: trade 100.00, bid 99.95, ask 100.05.
    void book(FD feed)
    {
        md::MarketEventSink& k = m.sink(feed);
        const std::int64_t now = clock.now().nanoseconds_since_epoch() - base_ns;
        k.on_applied(ev(T::TRADE, 1'000'000, 5, now));
        k.on_applied(ev(T::BEST_BID, 999'500, 10, now));
        k.on_applied(ev(T::BEST_ASK, 1'000'500, 20, now));
    }
    md::MarketStateResult snap(std::uint64_t instrument = inst_a)
    {
        return m.snapshot(d::InstrumentId{instrument});
    }
    const mm::DualFeedTypeStats& stats(FD feed, T type) const
    {
        return m.report()
            .feeds[static_cast<std::size_t>(feed)]
            .types[static_cast<std::size_t>(type)];
    }

    d::ManualClock clock;
    mm::DualFeedMarketData m;
};

d::MarketValidity validity(const md::MarketStateResult& r)
{
    return r.has_value() ? r.value().validity() : d::MarketValidity{false, false, false};
}

bool valid(const md::MarketStateResult& r) { return r.has_value() && validity(r).all_valid(); }

bool crossed(const md::MarketStateResult& r)
{
    return r.has_value() && !r.value().validity().not_crossed;
}

std::int64_t last_units(const md::MarketStateResult& r)
{
    return r.has_value() && r.value().last_valid_price() ? r.value().last_valid_price()->units()
                                                         : -1;
}

// ---------------------------------------------------------------------------
// Configuration
// ---------------------------------------------------------------------------

void expect_config(mm::DualFeedConfig config, DE want, std::string_view what)
{
    const d::ManualClock clock{t_at(0)};
    const auto r = mm::DualFeedMarketData::create(std::move(config), clock);
    check(!r.has_value() && r.error() == want,
          "config: " + std::string{what} + " is " + std::string{mm::to_string(want)});
}

void test_config()
{
    const d::ManualClock clock{t_at(0)};
    check(mm::DualFeedMarketData::create(make_config(), clock).has_value(),
          "config: the fixture is accepted");
    auto c = make_config();
    c.producer = d::ProducerId{0};
    expect_config(c, DE::CONFIG_IDENTITY_INVALID, "producer 0");
    c = make_config();
    c.first_contract_id = d::ContractId{0};
    expect_config(c, DE::CONFIG_IDENTITY_INVALID, "contract 0");
    c = make_config();
    c.first_sequence = d::SequenceNumber{0};
    expect_config(c, DE::CONFIG_IDENTITY_INVALID, "sequence 0");
    c = make_config();
    c.max_staleness = d::Duration{-1};
    expect_config(c, DE::CONFIG_STALENESS_INVALID, "negative staleness");
    c = make_config();
    c.max_staleness = d::Duration{0};
    check(mm::DualFeedMarketData::create(c, clock).has_value(), "config: zero staleness accepted");
    c = make_config(false, 0);
    expect_config(c, DE::CONFIG_RECENT_INVALID, "no remembered values");
    c = make_config(false, mm::max_dual_feed_recent_values + 1);
    expect_config(c, DE::CONFIG_RECENT_INVALID, "too many remembered values");
    check(mm::DualFeedMarketData::create(make_config(false, 1), clock).has_value() &&
              mm::DualFeedMarketData::create(make_config(false, mm::max_dual_feed_recent_values),
                                             clock)
                  .has_value(),
          "config: 1 and 16 remembered values accepted");
    c = make_config();
    c.match_window = d::Duration{0};
    expect_config(c, DE::CONFIG_WINDOW_INVALID, "zero window");
    c.match_window = d::Duration{-1};
    expect_config(c, DE::CONFIG_WINDOW_INVALID, "negative window");
    c.match_window = d::Duration{mm::max_dual_feed_match_window_ns + 1};
    expect_config(c, DE::CONFIG_WINDOW_INVALID, "window above 60 s");
    c.match_window = d::Duration{mm::max_dual_feed_match_window_ns};
    check(mm::DualFeedMarketData::create(c, clock).has_value(), "config: a 60 s window accepted");
    c = make_config();
    c.lead_bucket_bounds.clear();
    expect_config(c, DE::CONFIG_BUCKETS_INVALID, "no buckets");
    c.lead_bucket_bounds = bounds_ms({0, 5});
    expect_config(c, DE::CONFIG_BUCKETS_INVALID, "a zero bound");
    c.lead_bucket_bounds = bounds_ms({5, 5});
    expect_config(c, DE::CONFIG_BUCKETS_INVALID, "equal bounds");
    c.lead_bucket_bounds = bounds_ms({5, 1});
    expect_config(c, DE::CONFIG_BUCKETS_INVALID, "decreasing bounds");
    c.lead_bucket_bounds.clear();
    for (std::int64_t i = 1; i <= 33; ++i) {
        c.lead_bucket_bounds.emplace_back(i);
    }
    expect_config(c, DE::CONFIG_BUCKETS_INVALID, "33 bounds");
    c.lead_bucket_bounds.pop_back();
    check(mm::DualFeedMarketData::create(c, clock).has_value(), "config: 32 bounds accepted");
}

// ---------------------------------------------------------------------------
// First arrival, confirmations, repeats
// ---------------------------------------------------------------------------

void test_first_arrival()
{
    Rig r;
    r.at(10 * ms);
    r.s(T::BEST_BID, 999'500, 10);
    check(r.stats(FD::SECONDARY, T::BEST_BID).wins == 1 && r.m.report().changes_applied == 1,
          "first arrival: the secondary's new bid is applied and wins");
    r.at(13 * ms);
    r.p(T::BEST_BID, 999'500, 10);
    const auto& sb = r.stats(FD::SECONDARY, T::BEST_BID);
    const auto& pb = r.stats(FD::PRIMARY, T::BEST_BID);
    check(pb.confirmations == 1 && pb.wins == 0 && r.m.report().changes_applied == 1,
          "first arrival: the primary's same bid confirms and is not applied");
    check(sb.lead.count == 1 && sb.lead.sum_ns == 3 * ms && sb.lead.max_ns == 3 * ms &&
              sb.lead.buckets[1] == 1 && pb.lead.count == 0,
          "first arrival: the 3 ms lead is credited to the secondary");
    r.at(14 * ms);
    r.p(T::BEST_BID, 999'500, 10);
    r.s(T::BEST_BID, 999'500, 10);
    check(pb.repeats == 1 && sb.repeats == 1 && pb.confirmations == 1 && sb.lead.count == 1 &&
              r.m.report().changes_applied == 1,
          "first arrival: later matches are repeats");
    check(pb.observations == 2 && sb.observations == 2, "first arrival: observations counted");

    // A feed repeating its own value before the other confirms it earns no
    // confirmation and no lead.
    Rig o;
    o.s(T::BEST_BID, 999'500, 10);
    o.at(1 * ms);
    o.s(T::BEST_BID, 999'500, 10);
    const auto& os = o.stats(FD::SECONDARY, T::BEST_BID);
    check(os.repeats == 1 && os.confirmations == 0 && os.lead.count == 0,
          "first arrival: a feed's own repeat is not a confirmation");
    o.at(2 * ms);
    o.p(T::BEST_BID, 999'500, 10);
    check(o.stats(FD::PRIMARY, T::BEST_BID).confirmations == 1 && os.lead.count == 1 &&
              os.lead.sum_ns == 2 * ms,
          "first arrival: the other feed still confirms it afterwards");

    // A different size is a different value.
    r.at(15 * ms);
    r.p(T::BEST_BID, 999'500, 11);
    check(pb.wins == 1 && r.m.report().changes_applied == 2,
          "first arrival: a new size is a change");
    // Slots are per event type and per instrument.
    r.s(T::BEST_ASK, 999'500, 11);
    r.s(T::BEST_BID, 999'500, 11, 0, inst_b);
    check(r.stats(FD::SECONDARY, T::BEST_ASK).wins == 1 && sb.wins == 2 &&
              r.m.report().changes_applied == 4,
          "first arrival: the same value in another slot or instrument is a change");
}

// ---------------------------------------------------------------------------
// The remembered-value window
// ---------------------------------------------------------------------------

void test_late_values()
{
    // Ask 100.10; a bid of 100.20 crosses it, a bid of 100.00 does not.
    Rig r;
    r.p(T::TRADE, 1'000'000, 5);
    r.p(T::BEST_ASK, 1'001'000, 10);
    r.p(T::BEST_BID, 1'002'000, 10);
    check(crossed(r.snap()), "late: crossed by the first bid");
    r.at(100 * ms);
    r.p(T::BEST_BID, 1'000'000, 10);
    check(!crossed(r.snap()), "late: the newer bid uncrosses");
    r.at(300 * ms);
    r.s(T::BEST_BID, 1'002'000, 10);  // The older value, late.
    const auto& sb = r.stats(FD::SECONDARY, T::BEST_BID);
    check(!crossed(r.snap()) && sb.late == 1 && sb.confirmations == 1 && sb.wins == 0,
          "late: an older value never reverts the bid (a late confirmation)");
    check(r.stats(FD::PRIMARY, T::BEST_BID).lead.count == 1 &&
              r.stats(FD::PRIMARY, T::BEST_BID).lead.max_ns == 300 * ms,
          "late: the confirmation still credits the primary's lead");

    // At exactly the window it still matches; one nanosecond past it is a change.
    r.at(window_ns);
    r.s(T::BEST_BID, 1'002'000, 10);
    check(!crossed(r.snap()) && sb.late == 2 && sb.repeats == 1,
          "late: a match at exactly the window");
    r.at(window_ns + 1);
    r.s(T::BEST_BID, 1'002'000, 10);
    check(crossed(r.snap()) && sb.wins == 1, "late: past the window the old value is a change");

    // Depth: with two remembered values, a third value forgets the first.
    Rig q{make_config(false, 2)};
    q.p(T::TRADE, 1'000'000, 5);
    q.p(T::BEST_ASK, 1'001'000, 10);
    q.p(T::BEST_BID, 1'002'000, 10);  // A (crossed)
    q.at(1 * ms);
    q.p(T::BEST_BID, 1'000'000, 10);  // B
    q.at(2 * ms);
    q.p(T::BEST_BID, 999'000, 10);  // C: A is forgotten, never confirmed
    check(q.stats(FD::PRIMARY, T::BEST_BID).unconfirmed == 1,
          "depth: a forgotten unconfirmed value is counted");
    q.at(3 * ms);
    q.s(T::BEST_BID, 1'000'000, 10);  // B: still remembered (late)
    check(!crossed(q.snap()) && q.stats(FD::SECONDARY, T::BEST_BID).late == 1,
          "depth: a remembered older value is suppressed");
    q.s(T::BEST_BID, 1'002'000, 10);  // A: forgotten, so a change
    check(crossed(q.snap()) && q.stats(FD::SECONDARY, T::BEST_BID).wins == 1,
          "depth: a forgotten value is a change");
    q.at(4 * ms);
    q.p(T::BEST_BID, 998'000, 10);  // D: C forgotten unconfirmed; B was confirmed
    q.p(T::BEST_BID, 997'000, 10);  // E: the secondary's A forgotten unconfirmed
    check(q.stats(FD::PRIMARY, T::BEST_BID).unconfirmed == 2 &&
              q.stats(FD::SECONDARY, T::BEST_BID).unconfirmed == 1,
          "depth: confirmed values are not counted when forgotten");
}

// ---------------------------------------------------------------------------
// Invalid values and disagreements
// ---------------------------------------------------------------------------

void test_invalid_values()
{
    Rig r;
    r.book(FD::PRIMARY);
    check(valid(r.snap()), "invalid: a full primary book is valid");
    r.at(1 * ms);
    r.s(T::TRADE, 0, 5);
    const auto s1 = r.snap();
    check(!validity(s1).price_valid && last_units(s1) == 1'000'000 &&
              r.stats(FD::SECONDARY, T::TRADE).invalid == 1 &&
              r.stats(FD::SECONDARY, T::TRADE).wins == 0,
          "invalid: a zero price flags the trade slot and keeps the price");
    r.at(2 * ms);
    r.p(T::TRADE, 1'000'000, 5);  // The remembered value: a change while invalid.
    check(valid(r.snap()) && r.stats(FD::PRIMARY, T::TRADE).wins == 2,
          "invalid: a valid value always clears an invalid slot");
    r.at(3 * ms);
    r.p(T::BEST_ASK, 1'000'500, -1);
    check(!validity(r.snap()).price_valid && r.stats(FD::PRIMARY, T::BEST_ASK).invalid == 1,
          "invalid: a negative size flags the slot");
    r.at(4 * ms);
    r.s(T::BEST_ASK, 1'000'500, 20);
    check(valid(r.snap()), "invalid: the secondary's valid ask clears it");
    // An invalid value is never remembered: the same invalid value again is
    // another change.
    const auto changes = r.m.report().changes_applied;
    r.s(T::TRADE, -5, 5);
    r.s(T::TRADE, -5, 5);
    check(r.m.report().changes_applied == changes + 2 &&
              r.stats(FD::SECONDARY, T::TRADE).invalid == 3,
          "invalid: invalid values are never remembered");

    // An invalid value takes no place in the slot's memory: with two places,
    // B is still remembered after B, invalid, C.
    Rig v{make_config(false, 2)};
    v.p(T::BEST_BID, 1'000'000, 10);
    v.at(1 * ms);
    v.p(T::BEST_BID, 999'000, 10);  // B
    v.p(T::BEST_BID, 0, 10);        // Invalid.
    v.p(T::BEST_BID, 998'000, 10);  // C
    v.at(2 * ms);
    v.s(T::BEST_BID, 999'000, 10);
    check(v.stats(FD::SECONDARY, T::BEST_BID).late == 1 &&
              v.stats(FD::SECONDARY, T::BEST_BID).wins == 0 &&
              v.stats(FD::PRIMARY, T::BEST_BID).unconfirmed == 1,
          "invalid: an invalid value takes no place in the slot's memory");
}

void test_disagreements()
{
    Rig r;
    r.p(T::TRADE, 1'000'000, 5, 100 * second_ns);
    r.at(1 * ms);
    r.s(T::TRADE, 1'000'100, 5, 100 * second_ns);
    check(r.stats(FD::SECONDARY, T::TRADE).disagreements == 1 &&
              r.stats(FD::SECONDARY, T::TRADE).wins == 1,
          "disagree: same exchange time, other price (still a change)");
    r.s(T::TRADE, 1'000'200, 5, 100 * second_ns);
    check(r.stats(FD::SECONDARY, T::TRADE).disagreements == 1,
          "disagree: never against the feed's own value");
    r.p(T::TRADE, 1'000'300, 5, 101 * second_ns);
    check(r.stats(FD::PRIMARY, T::TRADE).disagreements == 0,
          "disagree: another exchange time is not compared");
    r.s(T::TRADE, 1'000'400, 6, 101 * second_ns);
    check(r.stats(FD::SECONDARY, T::TRADE).disagreements == 2,
          "disagree: the primary's value at the same time");
    r.p(T::BEST_BID, 999'000, 5, 100 * second_ns);
    r.s(T::BEST_BID, 999'100, 5, 100 * second_ns);
    check(r.stats(FD::SECONDARY, T::BEST_BID).disagreements == 0,
          "disagree: quotes are never compared");
    r.s(T::TRADE, 0, 6, 101 * second_ns);
    check(r.stats(FD::SECONDARY, T::TRADE).disagreements == 2,
          "disagree: an invalid value is not a disagreement");
}

// ---------------------------------------------------------------------------
// Freshness, gaps, failover
// ---------------------------------------------------------------------------

void test_failover_off()
{
    Rig r;
    r.book(FD::PRIMARY);
    check(valid(r.snap()) && r.m.feed_fresh(FD::PRIMARY, d::InstrumentId{inst_a}) &&
              !r.m.feed_fresh(FD::SECONDARY, d::InstrumentId{inst_a}),
          "failover off: valid with a fresh primary");
    // Only the secondary keeps reporting.
    r.at(staleness_ns);
    r.s(T::TRADE, 1'000'100, 5);
    check(valid(r.snap()), "failover off: the primary at exactly the limit is fresh");
    r.at(staleness_ns + 1);
    r.s(T::TRADE, 1'000'200, 5);
    const auto s1 = r.snap();
    check(!validity(s1).price_valid && last_units(s1) == 1'000'200 &&
              s1.value().age() == d::Duration{0} &&
              !r.m.feed_fresh(FD::PRIMARY, d::InstrumentId{inst_a}) &&
              r.m.feed_fresh(FD::SECONDARY, d::InstrumentId{inst_a}),
          "failover off: a stale primary makes the instrument stale, whatever XTS reports");
    // A primary repeat (a match) makes it fresh again.
    r.p(T::TRADE, 1'000'200, 5);
    check(valid(r.snap()) && r.stats(FD::PRIMARY, T::TRADE).confirmations == 1,
          "failover off: a primary confirmation refreshes the primary");

    // A primary gap: out of sequence and invalid until the primary reports.
    r.m.sink(FD::PRIMARY).on_gap();
    const auto s2 = r.snap();
    check(!validity(s2).in_sequence && !validity(s2).price_valid && r.m.report().feeds[0].gaps == 1,
          "failover off: a primary gap invalidates");
    r.at(staleness_ns + 2);
    r.s(T::TRADE, 1'000'300, 5);
    check(!validity(r.snap()).in_sequence, "failover off: the secondary cannot end the wait");
    r.m.sink(FD::PRIMARY).on_unchanged(d::InstrumentId{inst_a}, r.clock.now());
    check(valid(r.snap()) && r.m.report().feeds[0].unchanged == 1,
          "failover off: a primary unchanged report ends the wait");
    // A secondary gap changes nothing while the primary is fresh.
    r.m.sink(FD::SECONDARY).on_gap();
    check(valid(r.snap()), "failover off: a secondary gap is not required");
}

void test_failover_on()
{
    Rig r{make_config(true)};
    r.book(FD::PRIMARY);
    r.at(staleness_ns + 1);
    r.s(T::TRADE, 1'000'100, 5);
    check(valid(r.snap()), "failover on: a fresh secondary keeps the instrument valid");
    r.m.sink(FD::PRIMARY).on_gap();
    check(valid(r.snap()), "failover on: a primary gap alone does not invalidate");
    r.m.sink(FD::SECONDARY).on_gap();
    const auto s1 = r.snap();
    check(!validity(s1).in_sequence && !validity(s1).price_valid,
          "failover on: both feeds waiting is out of sequence");
    // Unchanged reports keep a quiet secondary fresh.
    r.at(staleness_ns + 100 * ms);
    r.m.sink(FD::SECONDARY).on_unchanged(d::InstrumentId{inst_a}, r.clock.now());
    check(valid(r.snap()), "failover on: an unchanged secondary report ends its wait");
    r.at(2 * staleness_ns + 100 * ms);
    r.m.sink(FD::SECONDARY).on_unchanged(d::InstrumentId{inst_a}, r.clock.now());
    const auto s2 = r.snap();
    check(valid(s2) && s2.value().age() == d::Duration{0},
          "failover on: unchanged reports keep the merged state current");
    r.at(3 * staleness_ns + 100 * ms + 1);
    check(!validity(r.snap()).price_valid, "failover on: both feeds stale");
    // Unchanged reports for an instrument not subscribed, or from the future,
    // are ignored.
    r.m.sink(FD::SECONDARY).on_unchanged(d::InstrumentId{inst_x}, r.clock.now());
    r.m.sink(FD::SECONDARY).on_unchanged(d::InstrumentId{inst_a}, t_at(4 * staleness_ns));
    check(r.m.report().feeds[1].unchanged == 2 && !validity(r.snap()).price_valid,
          "failover on: unchanged reports for other instruments or later times ignored");
}

// ---------------------------------------------------------------------------
// Direct events and port rules
// ---------------------------------------------------------------------------

void test_direct_events()
{
    Rig r{make_config(true)};
    md::MarketDataPort& port = r.m;
    check(!port.on_event(ev(T::TRADE, 1'000'000, 5, 0)) &&
              !port.on_event(ev(T::BEST_BID, 999'500, 5, 0)) &&
              !port.on_event(ev(T::BEST_ASK, 1'000'500, 5, 0)),
          "direct: applied");
    const auto s1 = r.snap();
    check(s1.has_value() && !validity(s1).price_valid && last_units(s1) == 1'000'000 &&
              r.m.report().direct_events == 3 && r.m.report().changes_applied == 3,
          "direct: applied but never valid without a fresh feed");
    check(!port.on_event(ev(T::TRADE, 1'000'000, 5, 0)) && r.m.report().changes_applied == 3 &&
              r.m.report().direct_events == 4,
          "direct: a match is accepted and changes nothing");
    // A feed matching a direct value is a repeat (no lead credited).
    r.p(T::TRADE, 1'000'000, 5);
    check(r.stats(FD::PRIMARY, T::TRADE).repeats == 1 &&
              r.stats(FD::PRIMARY, T::TRADE).confirmations == 0 && valid(r.snap()),
          "direct: a feed matching a direct value repeats and refreshes the feed");
    check(port.on_event(ev(T::TRADE, 1'000'000, 5, 0, 0, inst_x)) == ME::NOT_SUBSCRIBED,
          "direct: not subscribed");
    check(port.on_event(ev(T::TRADE, 1'000'000, 5, 1)) == ME::FUTURE_EVENT, "direct: future event");
    check(r.m.report().direct_events == 4, "direct: refusals not counted as accepted");
}

void test_port_rules()
{
    Rig r;
    md::MarketDataPort& port = r.m;
    check(port.subscribe(d::InstrumentId{0}) == ME::INVALID_INSTRUMENT &&
              port.subscribe(d::InstrumentId{inst_a}) == ME::ALREADY_SUBSCRIBED,
          "port: subscribe refusals");
    check(port.snapshot(d::InstrumentId{0}).error() == ME::INVALID_INSTRUMENT &&
              port.snapshot(d::InstrumentId{inst_x}).error() == ME::NOT_SUBSCRIBED &&
              port.snapshot(d::InstrumentId{inst_a}).error() == ME::NO_DATA,
          "port: snapshot refusals");
    // An unchanged report alone is not data.
    r.m.sink(FD::PRIMARY).on_unchanged(d::InstrumentId{inst_a}, r.clock.now());
    check(r.snap().error() == ME::NO_DATA, "port: no data before a change");

    r.p(T::TRADE, 1'000'000, 5, 0, inst_x);
    check(r.stats(FD::PRIMARY, T::TRADE).refused == 1 &&
              r.stats(FD::PRIMARY, T::TRADE).observations == 1,
          "port: a feed observation for an instrument not subscribed is refused");
    r.m.sink(FD::PRIMARY).on_applied(ev(T::TRADE, 1'000'000, 5, 5));
    // (The unchanged report above set the primary's last observation to 0.)
    check(r.stats(FD::PRIMARY, T::TRADE).refused == 2 && r.m.report().changes_applied == 0 &&
              r.m.report().feeds[0].last_observation == t_at(0),
          "port: a future feed observation is refused and refreshes nothing");

    // Staleness of the merged state at the limit and one nanosecond past it.
    r.book(FD::PRIMARY);
    r.at(staleness_ns);
    const auto at_limit = r.snap();
    check(valid(at_limit) && at_limit.value().age() == d::Duration{staleness_ns} &&
              at_limit.value().as_of() == t_at(staleness_ns),
          "port: fresh at exactly the limit");
    r.at(staleness_ns + 1);
    check(!validity(r.snap()).price_valid, "port: stale one nanosecond past");

    // Crossed and locked books.
    Rig q;
    q.book(FD::PRIMARY);
    q.p(T::BEST_BID, 1'000'500, 10);  // Equal to the ask: locked.
    check(crossed(q.snap()), "port: a locked book counts as crossed");
    q.p(T::BEST_BID, 999'000, 10);
    check(!crossed(q.snap()) && valid(q.snap()), "port: uncrossed");

    // Each snapshot has a new contract identity, produced now.
    Rig k;
    k.book(FD::PRIMARY);
    const auto s1 = k.snap();
    const auto s2 = k.snap();
    check(s1.has_value() && s2.has_value() &&
              s1.value().header().id().value() == first_contract + 3 &&
              s2.value().header().id().value() == first_contract + 4 &&
              s2.value().header().sequence().value() == first_sequence + 4 &&
              s2.value().header().producer().value() == producer,
          "port: snapshots continue the merge's identity after three changes");
}

// ---------------------------------------------------------------------------
// Latches
// ---------------------------------------------------------------------------

void test_latches()
{
    Rig r;
    r.book(FD::PRIMARY);
    r.at(10 * ms);
    (void)r.snap();
    r.at(5 * ms);
    check(r.snap().error() == ME::CLOCK_REGRESSION && r.m.failed() &&
              r.m.failure() == ME::CLOCK_REGRESSION,
          "latch: clock regression");
    r.at(20 * ms);
    const auto before = r.m.report();
    r.p(T::TRADE, 1'000'100, 5);
    r.m.sink(FD::SECONDARY).on_gap();
    r.m.sink(FD::SECONDARY).on_unchanged(d::InstrumentId{inst_a}, r.clock.now());
    check(r.m.report() == before, "latch: sink reports ignored");
    md::MarketDataPort& port = r.m;
    check(port.snapshot(d::InstrumentId{inst_a}).error() == ME::ADAPTER_FAILED &&
              port.subscribe(d::InstrumentId{inst_x}) == ME::ADAPTER_FAILED &&
              port.on_event(ev(T::TRADE, 1, 1, 0)) == ME::ADAPTER_FAILED &&
              !r.m.feed_fresh(FD::PRIMARY, d::InstrumentId{inst_a}),
          "latch: every later call fails");

    // A clock regression seen through a sink latches too.
    Rig g;
    g.at(10 * ms);
    g.p(T::TRADE, 1'000'000, 5);
    g.at(5 * ms);
    g.p(T::TRADE, 1'000'100, 5);
    check(g.m.failure() == ME::CLOCK_REGRESSION && g.m.report().changes_applied == 1,
          "latch: clock regression through a sink");

    // Contract identity exhaustion.
    auto c = make_config();
    c.first_contract_id = d::ContractId{std::numeric_limits<std::uint64_t>::max()};
    Rig e{c};
    e.p(T::TRADE, 1'000'000, 5);
    check(!e.m.failed() && e.m.report().changes_applied == 1, "latch: the last contract ID used");
    e.p(T::TRADE, 1'000'100, 5);
    check(e.m.failure() == ME::IDENTITY_EXHAUSTED && e.m.report().changes_applied == 1,
          "latch: contract identity exhausted");

    // Contract sequence exhaustion.
    c = make_config();
    c.first_sequence = d::SequenceNumber{std::numeric_limits<std::uint64_t>::max()};
    Rig q{c};
    q.p(T::TRADE, 1'000'000, 5);
    check(q.snap().error() == ME::IDENTITY_EXHAUSTED, "latch: contract sequence exhausted");
}

// ---------------------------------------------------------------------------
// Statistics
// ---------------------------------------------------------------------------

void test_statistics()
{
    // Leads 0.5, 3, 3, 7, and 20 ms over bounds 1, 5, 10 ms.
    Rig r;
    const std::int64_t leads[] = {500'000, 3 * ms, 3 * ms, 7 * ms, 20 * ms};
    std::int64_t t = 0;
    std::int64_t price = 1'000'000;
    for (const std::int64_t lead : leads) {
        r.at(t);
        r.s(T::TRADE, price, 1);
        r.at(t + lead);
        r.p(T::TRADE, price, 1);
        t += 100 * ms;
        price += 100;
    }
    const auto& lead = r.stats(FD::SECONDARY, T::TRADE).lead;
    const auto& bounds = r.m.config().lead_bucket_bounds;
    check(lead.count == 5 && lead.sum_ns == 33'500'000 && lead.max_ns == 20 * ms &&
              lead.bucket_count == 4 && lead.buckets[0] == 1 && lead.buckets[1] == 2 &&
              lead.buckets[2] == 1 && lead.buckets[3] == 1,
          "stats: lead count, sum, maximum, and buckets");
    check(mm::lead_percentile(lead, bounds, 1, 2) == d::Duration{5 * ms} &&
              mm::lead_percentile(lead, bounds, 9, 10) == d::Duration{20 * ms} &&
              mm::lead_percentile(lead, bounds, 1, 5) == d::Duration{1 * ms} &&
              mm::lead_percentile(lead, bounds, 4, 5) == d::Duration{10 * ms} &&
              mm::lead_percentile(lead, bounds, 1, 1) == d::Duration{20 * ms},
          "stats: p50 5 ms, p90 the maximum, p20 1 ms, p80 10 ms, p100 the maximum");
    check(!mm::lead_percentile(lead, bounds, 0, 2) && !mm::lead_percentile(lead, bounds, 3, 2) &&
              !mm::lead_percentile(lead, bounds, 1, 0) &&
              !mm::lead_percentile(lead, bounds_ms({1, 5}), 1, 2) &&
              !mm::lead_percentile(mm::DualFeedLeadStats{}, bounds, 1, 2),
          "stats: percentile refusals");
    check(r.stats(FD::PRIMARY, T::TRADE).confirmations == 5 &&
              r.stats(FD::PRIMARY, T::TRADE).lead.count == 0 &&
              r.stats(FD::PRIMARY, T::TRADE).lead.bucket_count == 4,
          "stats: the confirming feed earns no lead");
    // Silence: secondary observations at 0, 100, 200, 300, 400, and 425 ms
    // (the last silence is not the longest); primary at 0.5, 103, 203, 307,
    // and 420 ms.
    r.at(425 * ms);
    r.s(T::BEST_BID, 999'000, 1);
    const auto& feeds = r.m.report().feeds;
    check(feeds[1].longest_silence == d::Duration{100 * ms} &&
              feeds[1].last_observation == t_at(425 * ms) &&
              feeds[0].longest_silence == d::Duration{113 * ms} &&
              feeds[0].last_observation == t_at(420 * ms),
          "stats: longest silence and last observation per feed");

    // A confirmation received before the value counts as no lead.
    Rig n;
    n.at(10 * ms);
    n.p(T::BEST_ASK, 1'000'500, 1);
    n.m.sink(FD::SECONDARY).on_applied(ev(T::BEST_ASK, 1'000'500, 1, 4 * ms));
    const auto& nl = n.stats(FD::PRIMARY, T::BEST_ASK).lead;
    check(nl.count == 1 && nl.sum_ns == 0 && nl.buckets[0] == 1,
          "stats: an earlier receive time counts as zero lead");

    // A lead exactly at a bound falls in that bound's bucket.
    Rig b;
    b.s(T::BEST_BID, 999'000, 1);
    b.at(5 * ms);
    b.p(T::BEST_BID, 999'000, 1);
    const auto& bl = b.stats(FD::SECONDARY, T::BEST_BID).lead;
    check(bl.count == 1 && bl.buckets[1] == 1 && bl.buckets[2] == 0,
          "stats: a lead at a bound is counted in that bound's bucket");
}

// ---------------------------------------------------------------------------
// Sinks
// ---------------------------------------------------------------------------

void test_sinks()
{
    d::ManualClock clock{t_at(0)};
    auto created = mm::DualFeedMarketData::create(make_config(), clock);
    check(created.has_value(), "sinks: created");
    md::MarketEventSink& primary = created.value().sink(FD::PRIMARY);
    md::MarketEventSink& unknown = created.value().sink(static_cast<FD>(7));
    check(&primary != &created.value().sink(FD::SECONDARY) && &unknown != &primary,
          "sinks: one per feed, another for an unknown feed");
    mm::DualFeedMarketData moved{std::move(created.value())};
    check(!moved.subscribe(d::InstrumentId{inst_a}), "sinks: subscribed after the move");
    check(&moved.sink(FD::PRIMARY) == &primary, "sinks: the address survives a move");
    primary.on_applied(ev(T::TRADE, 1'000'000, 5, 0));
    check(moved.report().changes_applied == 1 && moved.report().feeds[0].types[0].wins == 1,
          "sinks: a sink taken before the move reports to the moved merge");
    unknown.on_applied(ev(T::TRADE, 1'000'100, 5, 0));
    unknown.on_gap();
    unknown.on_unchanged(d::InstrumentId{inst_a}, t_at(0));
    check(moved.report().changes_applied == 1 && moved.report().feeds[0].gaps == 0 &&
              moved.report().feeds[1].gaps == 0 && moved.report().feeds[0].unchanged == 0 &&
              moved.report().feeds[1].unchanged == 0,
          "sinks: an unknown feed's reports are ignored");
}

// ---------------------------------------------------------------------------
// End to end: the DhanHQ and XTS adapters report through the sinks
// ---------------------------------------------------------------------------

namespace dw = trading_platform::adapters::dhan_feed_wire;
namespace xw = trading_platform::adapters::xts_md_wire;

constexpr std::uint8_t dhan_segment = 2;
constexpr std::int32_t dhan_security = 4242;
constexpr std::int16_t xts_segment = 2;
constexpr std::int32_t xts_instrument = 4242;
constexpr std::string_view xts_event = "md-binary";

class ByteWriter {
  public:
    explicit ByteWriter(std::size_t size = 0) : bytes(size, std::uint8_t{0}) {}
    void put(std::size_t at, std::uint64_t v, int n)
    {
        for (int i = 0; i < n; ++i) {
            bytes.at(at + static_cast<std::size_t>(i)) = static_cast<std::uint8_t>(v >> (8 * i));
        }
    }
    void append(std::uint64_t v, int n)
    {
        for (int i = 0; i < n; ++i) {
            bytes.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
        }
    }
    std::vector<std::uint8_t> bytes;
};

// A DhanHQ Full packet (synthetic key).
std::vector<std::uint8_t> dhan_full(float last, std::int16_t quantity, float bid,
                                    std::int32_t bid_quantity, float ask, std::int32_t ask_quantity,
                                    std::int32_t seconds)
{
    ByteWriter p{dw::full_size};
    p.put(dw::header_code_offset, dw::code_full, 1);
    p.put(dw::header_length_offset, dw::full_size, 2);
    p.put(dw::header_segment_offset, dhan_segment, 1);
    p.put(dw::header_security_offset, static_cast<std::uint32_t>(dhan_security), 4);
    p.put(dw::last_price_offset, std::bit_cast<std::uint32_t>(last), 4);
    p.put(dw::last_quantity_offset, static_cast<std::uint16_t>(quantity), 2);
    p.put(dw::trade_time_offset, static_cast<std::uint32_t>(seconds), 4);
    p.put(dw::depth_offset + dw::depth_bid_quantity_offset,
          static_cast<std::uint32_t>(bid_quantity), 4);
    p.put(dw::depth_offset + dw::depth_ask_quantity_offset,
          static_cast<std::uint32_t>(ask_quantity), 4);
    p.put(dw::depth_offset + dw::depth_bid_price_offset, std::bit_cast<std::uint32_t>(bid), 4);
    p.put(dw::depth_offset + dw::depth_ask_price_offset, std::bit_cast<std::uint32_t>(ask), 4);
    return std::move(p.bytes);
}

std::vector<std::uint8_t> dhan_disconnect()
{
    ByteWriter p{dw::disconnect_size};
    p.put(dw::header_code_offset, dw::code_disconnect, 1);
    p.put(dw::header_length_offset, dw::disconnect_size, 2);
    p.put(dw::disconnect_reason_offset, 805, 2);
    return std::move(p.bytes);
}

// An uncompressed XTS 1501 touchline packet, binary64 prices (synthetic key).
std::vector<std::uint8_t> xts_touchline(double last, std::int64_t quantity, double bid,
                                        std::int64_t bid_size, double ask, std::int64_t ask_size,
                                        std::uint64_t sequence, std::uint32_t seconds,
                                        std::uint32_t trade_seconds, std::int64_t volume)
{
    ByteWriter m;
    m.append(xw::code_touchline, 2);
    m.append(4, 2);  // Message version.
    m.append(0, 2);
    m.append(0, 8);
    m.append(sequence, 8);
    m.append(0, 4);
    m.append(static_cast<std::uint16_t>(xts_segment), 2);
    m.append(static_cast<std::uint32_t>(xts_instrument), 4);
    m.append(seconds, 8);
    const auto row = [&m](std::int64_t size, double price) {
        m.append(static_cast<std::uint64_t>(size), 8);
        m.append(std::bit_cast<std::uint64_t>(price), 8);
        m.append(1, 4);
        m.append(0, 2);
    };
    row(bid_size, bid);
    row(ask_size, ask);
    m.append(seconds, 8);  // Last update time.
    m.append(std::bit_cast<std::uint64_t>(last), 8);
    m.append(static_cast<std::uint64_t>(quantity), 8);
    m.append(0, 8);
    m.append(0, 8);
    m.append(static_cast<std::uint64_t>(volume), 8);
    m.append(std::bit_cast<std::uint64_t>(last), 8);  // Average price (not read).
    m.append(trade_seconds, 8);                       // Last trade time.
    for (int i = 0; i < 6; ++i) {
        m.append(std::bit_cast<std::uint64_t>(last), 8);  // Session statistics (not read).
    }
    m.append(0, 2);
    m.append(0, 2);
    m.append(1, 2);
    m.append(1, 2);
    ByteWriter p;
    p.append(xw::flag_plain, 1);
    p.append(xw::code_touchline, 2);
    p.append(static_cast<std::uint16_t>(xts_segment), 2);
    p.append(static_cast<std::uint32_t>(xts_instrument), 4);
    p.append(1, 2);
    p.append(1, 2);
    p.append(m.bytes.size(), 2);
    p.bytes.insert(p.bytes.end(), m.bytes.begin(), m.bytes.end());
    return std::move(p.bytes);
}

class MockDhan final : public ad::DhanFeedTransportPort {
  public:
    ad::DhanFeedOpenStatus open(const ad::DhanFeedSubscription&) noexcept override
    {
        return ad::DhanFeedOpenStatus::STARTED;
    }
    std::optional<ad::DhanFeedFrame> poll() noexcept override
    {
        if (frames.empty()) {
            return std::nullopt;
        }
        ad::DhanFeedFrame f = std::move(frames.front());
        frames.pop_front();
        return f;
    }
    void close() noexcept override {}

    std::deque<ad::DhanFeedFrame> frames;
};

class MockXts final : public ad::SocketIoTransportPort {
  public:
    ad::SocketIoOpenStatus open(const ad::SocketIoSubscription&) noexcept override
    {
        return ad::SocketIoOpenStatus::STARTED;
    }
    std::optional<ad::SocketIoFrame> poll() noexcept override
    {
        if (frames.empty()) {
            return std::nullopt;
        }
        ad::SocketIoFrame f = std::move(frames.front());
        frames.pop_front();
        return f;
    }
    void close() noexcept override {}

    std::deque<ad::SocketIoFrame> frames;
};

ad::DhanMarketDataConfig dhan_config(md::MarketEventSink* sink)
{
    return ad::DhanMarketDataConfig{{{dhan_segment, dhan_security, d::InstrumentId{inst_a}}},
                                    ad::DhanFeedMode::FULL,
                                    d::ProducerId{31},
                                    d::ContractId{1},
                                    d::SequenceNumber{1},
                                    d::Duration{staleness_ns},
                                    d::Duration{5 * second_ns},
                                    16,
                                    sink};
}

ad::XtsMarketDataConfig xts_config(md::MarketEventSink* sink)
{
    return ad::XtsMarketDataConfig{{{xts_segment, xts_instrument, d::InstrumentId{inst_a}}},
                                   {std::string{xts_event}},
                                   ad::XtsPriceEncoding::BINARY64,
                                   {},
                                   d::Duration{19'800LL * second_ns},
                                   d::ProducerId{32},
                                   d::ContractId{1},
                                   d::SequenceNumber{1},
                                   d::Duration{staleness_ns},
                                   d::Duration{5 * second_ns},
                                   16,
                                   sink};
}

ad::SocketIoFrame xts_frame(std::vector<std::uint8_t> attachment)
{
    return ad::SocketIoFrame{
        ad::SocketIoFrameKind::EVENT, std::string{xts_event}, {}, {std::move(attachment)}};
}

struct FlowResult {
    std::optional<d::Sha256Digest> dhan_digest;
    std::optional<d::Sha256Digest> xts_digest;
};

// Runs the same scripted session; the sinks are given only when `merge` is
// set.
FlowResult run_flow(d::ManualClock& clock, mm::DualFeedMarketData* merge)
{
    auto dhan_created = ad::DhanMarketDataAdapter::create(
        dhan_config(merge != nullptr ? &merge->sink(FD::PRIMARY) : nullptr), clock);
    auto xts_created = ad::XtsMarketDataAdapter::create(
        xts_config(merge != nullptr ? &merge->sink(FD::SECONDARY) : nullptr), clock);
    if (!dhan_created.has_value() || !xts_created.has_value()) {
        check(false, "flow: adapters created");
        return {};
    }
    ad::DhanMarketDataAdapter& dhan = dhan_created.value();
    ad::XtsMarketDataAdapter& xts = xts_created.value();
    check(!dhan.subscribe(d::InstrumentId{inst_a}) && !xts.subscribe(d::InstrumentId{inst_a}),
          "flow: adapters subscribed");
    MockDhan dhan_feed;
    MockXts xts_feed;
    dhan_feed.frames.push_back({ad::DhanFeedFrameKind::CONNECTED, {}});
    xts_feed.frames.push_back({ad::SocketIoFrameKind::CONNECTED, {}, {}, {}});

    // 100.00 / 100.05, last 100.02 x 25: XTS first, DhanHQ 4 ms later.
    constexpr std::uint32_t xts_seconds = 1'475'767'000;
    constexpr std::int32_t dhan_seconds = 1'790'000'000;
    xts_feed.frames.push_back(xts_frame(
        xts_touchline(100.02, 25, 100.00, 50, 100.05, 60, 1, xts_seconds, xts_seconds, 1000)));
    clock.set_time(t_at(10 * ms));
    (void)xts.pump(xts_feed);
    (void)dhan.pump(dhan_feed);
    dhan_feed.frames.push_back({ad::DhanFeedFrameKind::PACKET,
                                dhan_full(100.02f, 25, 100.00f, 50, 100.05f, 60, dhan_seconds)});
    clock.set_time(t_at(14 * ms));
    (void)dhan.pump(dhan_feed);
    // XTS repeats the same touchline: unchanged.
    xts_feed.frames.push_back(xts_frame(
        xts_touchline(100.02, 25, 100.00, 50, 100.05, 60, 2, xts_seconds, xts_seconds, 1000)));
    clock.set_time(t_at(20 * ms));
    (void)xts.pump(xts_feed);
    // DhanHQ moves the bid first; XTS follows 2 ms later.
    dhan_feed.frames.push_back({ad::DhanFeedFrameKind::PACKET,
                                dhan_full(100.02f, 25, 100.01f, 40, 100.05f, 60, dhan_seconds)});
    clock.set_time(t_at(30 * ms));
    (void)dhan.pump(dhan_feed);
    // A newer message second; the trade (volume and trade time) is unchanged,
    // so XTS emits only the bid.
    xts_feed.frames.push_back(xts_frame(
        xts_touchline(100.02, 25, 100.01, 40, 100.05, 60, 3, xts_seconds + 1, xts_seconds, 1000)));
    clock.set_time(t_at(32 * ms));
    (void)xts.pump(xts_feed);

    if (merge != nullptr) {
        check(valid(merge->snapshot(d::InstrumentId{inst_a})), "flow: merged state valid");
    }
    // The DhanHQ venue disconnects.
    dhan_feed.frames.push_back({ad::DhanFeedFrameKind::PACKET, dhan_disconnect()});
    clock.set_time(t_at(40 * ms));
    (void)dhan.pump(dhan_feed);
    return FlowResult{dhan.digest(), xts.digest()};
}

void test_end_to_end()
{
    d::ManualClock clock{t_at(0)};
    auto merge = make_merge(clock, make_config());
    check(!merge.subscribe(d::InstrumentId{inst_a}), "flow: merge subscribed");
    const FlowResult with = run_flow(clock, &merge);

    const auto& report = merge.report();
    const auto& sd = report.feeds[1];
    const auto& pd = report.feeds[0];
    const auto type = [](const mm::DualFeedFeedStats& f, T t) -> const mm::DualFeedTypeStats& {
        return f.types[static_cast<std::size_t>(t)];
    };
    check(type(sd, T::TRADE).wins == 1 && type(sd, T::BEST_BID).wins == 1 &&
              type(sd, T::BEST_ASK).wins == 1,
          "flow: XTS first with the trade, bid, and ask");
    check(type(pd, T::TRADE).confirmations == 1 && type(pd, T::BEST_BID).confirmations == 1 &&
              type(pd, T::BEST_ASK).confirmations == 1,
          "flow: DhanHQ confirms all three");
    check(type(sd, T::BEST_BID).lead.count == 1 && type(sd, T::BEST_BID).lead.sum_ns == 4 * ms &&
              type(sd, T::TRADE).lead.sum_ns == 4 * ms,
          "flow: XTS led by 4 ms");
    check(sd.unchanged == 1, "flow: the repeated XTS touchline reported unchanged");
    check(type(pd, T::BEST_BID).wins == 1 && type(sd, T::BEST_BID).confirmations == 1 &&
              type(pd, T::BEST_BID).lead.sum_ns == 2 * ms,
          "flow: DhanHQ first with the new bid, XTS 2 ms behind");
    check(type(pd, T::TRADE).repeats == 1 && type(pd, T::BEST_ASK).repeats == 1 &&
              type(sd, T::TRADE).repeats == 0 && type(sd, T::BEST_ASK).repeats == 0 &&
              type(sd, T::TRADE).observations == 1 && type(sd, T::BEST_BID).observations == 2,
          "flow: unchanged values from DhanHQ repeat; XTS emits only its changed bid");
    check(report.changes_applied == 4 && pd.gaps == 1 && sd.gaps == 0,
          "flow: four changes and the DhanHQ gap");
    const auto after = merge.snapshot(d::InstrumentId{inst_a});
    check(after.has_value() && !validity(after).in_sequence && !validity(after).price_valid &&
              last_units(after) == 1'000'200,
          "flow: after the DhanHQ disconnect the instrument is invalid (failover off)");

    // The adapters' own digests do not depend on the sinks.
    d::ManualClock bare_clock{t_at(0)};
    const FlowResult without = run_flow(bare_clock, nullptr);
    check(with.dhan_digest && with.xts_digest && with.dhan_digest == without.dhan_digest &&
              with.xts_digest == without.xts_digest,
          "flow: adapter digests identical with and without sinks");
}

// ---------------------------------------------------------------------------
// Digest
// ---------------------------------------------------------------------------

std::optional<d::Sha256Digest> run_session(std::int64_t step, std::int64_t price)
{
    Rig r;
    for (std::int64_t i = 1; i <= 5; ++i) {
        r.at(i * step);
        r.p(T::TRADE, price + i, 5);
        r.s(T::TRADE, price + i, 5);
        (void)r.snap();
    }
    return r.m.digest();
}

void test_digest()
{
    const auto a = run_session(1'000, 1'000'000);
    const auto b = run_session(1'000, 1'000'000);
    check(a && b && *a == *b && !a->is_zero(), "digest: identical inputs, identical digests");
    const auto c = run_session(1'001, 1'000'000);
    const auto e = run_session(1'000, 1'000'001);
    check(c && e && *a != *c && *a != *e, "digest: different times or prices differ");

    // The layout: one change, encoded by hand (tag, version, header,
    // instrument, type, price, size, exchange time, receive time, merged feed
    // sequence, outcome), length-prefixed. Matches add nothing.
    Rig r;
    r.at(25);
    r.s(T::BEST_ASK, 2'453'500, 7, 3 * second_ns);
    r.p(T::BEST_ASK, 2'453'500, 7, 3 * second_ns);
    std::vector<std::uint8_t> record;
    const auto u64 = [&record](std::uint64_t v) {
        for (int i = 0; i < 8; ++i) {
            record.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
        }
    };
    const auto i64 = [&u64](std::int64_t v) { u64(static_cast<std::uint64_t>(v)); };
    record.push_back(1);
    record.push_back(1);
    u64(first_contract);
    u64(producer);
    u64(first_sequence);
    i64(base_ns + 25);
    u64(inst_a);
    record.push_back(2);
    i64(2'453'500);
    i64(7);
    i64(base_ns + 3 * second_ns);
    i64(base_ns + 25);
    u64(1);
    record.push_back(0);
    trading_platform::audit::Sha256 hasher;
    const auto size = static_cast<std::uint32_t>(record.size());
    const std::uint8_t prefix[4] = {
        static_cast<std::uint8_t>(size), static_cast<std::uint8_t>(size >> 8),
        static_cast<std::uint8_t>(size >> 16), static_cast<std::uint8_t>(size >> 24)};
    hasher.update(std::span<const std::uint8_t>{prefix});
    hasher.update(std::span<const std::uint8_t>{record});
    const auto want = hasher.finish();
    check(record.size() == 84 && want && r.m.digest() == want,
          "digest: the documented event layout with the merged sequence 1");
}

// ---------------------------------------------------------------------------
// Source scans
// ---------------------------------------------------------------------------

constexpr std::string_view banned_tokens[] = {
    // Ambient time.
    "system_clock", "steady_clock", "high_resolution_clock", "utc_clock", "file_clock", "<chrono>",
    "<ctime>", "<time.h>", "std::time(", "timespec_get", "gettimeofday", "clock_gettime",
    "GetSystemTime", "GetTickCount", "QueryPerformanceCounter", "SystemClock",
    // File I/O and environment.
    "<windows.h>", "<fstream>", "<iostream>", "<cstdio>", "<stdio.h>", "<filesystem>", "<io.h>",
    "<unistd.h>", "fopen", "CreateFile", "getenv", "printf", "std::cout",
    // Network (ADR-0004 E4).
    "<winsock", "<ws2", "<sys/socket.h>", "<netinet", "<netdb.h>", "WSAStartup", "socket(",
    "getaddrinfo", "gethostbyname", "WinHttp", "InternetOpen", "curl_", "<curl", "localhost",
    "127.0.0.1", "websocketpp", "boost/asio", "<asio", "<boost/", "ixwebsocket", "uWebSockets",
    // Threads and randomness.
    "<thread>", "std::thread", "std::jthread", "<mutex>", "<atomic>", "<future>", "std::async",
    "CreateThread", "_beginthread", "<condition_variable>", "<random>", "rand(", "random_device",
    "mt19937",
    // Debug-only checks; unchecked byte reinterpretation.
    "<cassert>", "reinterpret_cast", "memcpy", "<cstring>",
    // No execution path and no adapter: the merge knows no venue.
    "ExecutionRequest", "ExecutionIssuanceKey", "::issue(", "trading_platform::rms",
    "trading_platform/rms/", "trading_platform/execution/", "trading_platform/orchestration/",
    "trading_platform/kill_switch/", "trading_platform/reconciliation/", "trading_platform/replay/",
    "trading_platform/observability/", "trading_platform/shadow/", "trading_platform/sandbox/",
    "trading_platform/adapters/", "trading_platform::adapters", "OperatorConsole", "submit"};

std::vector<std::string> findings_in(const std::string& text)
{
    std::vector<std::string> found;
    for (const std::string_view token : banned_tokens) {
        if (text.find(token) != std::string::npos) {
            found.emplace_back(token);
        }
    }
    constexpr std::string_view runtime_assert = "assert(";
    constexpr std::string_view compile_time = "static_";
    for (std::size_t pos = text.find(runtime_assert); pos != std::string::npos;
         pos = text.find(runtime_assert, pos + 1)) {
        if (pos < compile_time.size() ||
            std::string_view{text}.substr(pos - compile_time.size(), compile_time.size()) !=
                compile_time) {
            found.emplace_back(runtime_assert);
        }
    }
    std::string folded{text};
    for (char& ch : folded) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    for (const std::string_view word : {"http://", "https://", "wss://", "ws://", ".com", ".net",
                                        ".in/", ".io/", "dhan", "xts", "symphony"}) {
        if (folded.find(word) != std::string::npos) {
            found.emplace_back(word);
        }
    }
    return found;
}

void check_includes(const std::filesystem::path& file, const std::string& text)
{
    std::istringstream lines{text};
    std::string line;
    while (std::getline(lines, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.rfind("#include <trading_platform/", 0) == 0) {
            const bool allowed =
                line.rfind("#include <trading_platform/domain/", 0) == 0 ||
                line == "#include <trading_platform/market_data/market_data_port.hpp>" ||
                line == "#include <trading_platform/audit/sha256.hpp>" ||
                line == "#include <trading_platform/market_data_merge/dual_feed_market_data.hpp>";
            check(allowed, "scan: allowed include in " + file.string() + ": " + line);
        } else if (line.rfind("#include \"", 0) == 0) {
            check(false, "scan: no quoted include in " + file.string() + ": " + line);
        }
    }
}

void test_source_scan(const std::filesystem::path& root)
{
    const auto header =
        root / "include" / "trading_platform" / "market_data_merge" / "dual_feed_market_data.hpp";
    const auto source = root / "src" / "market_data_merge" / "dual_feed_market_data.cpp";
    const auto cmake = root / "src" / "market_data_merge" / "CMakeLists.txt";
    for (const auto& file : {header, source}) {
        const std::string text = read_text(file);
        // The comments name the venues (A2-3); the code does not. Only the
        // text outside comments is scanned for venue names.
        std::string code;
        bool line_comment = false;
        for (std::size_t i = 0; i < text.size(); ++i) {
            if (line_comment) {
                line_comment = text[i] != '\n';
                continue;
            }
            if (text[i] == '/' && i + 1 < text.size() && text[i + 1] == '/') {
                line_comment = true;
                continue;
            }
            code.push_back(text[i]);
        }
        for (const std::string& finding : findings_in(code)) {
            check(false, "scan: '" + finding + "' in " + file.string());
        }
        check_includes(file, text);
    }

    // The target links domain_contracts, market_data_api, and audit_api only.
    std::string cm = read_text(cmake);
    for (char& ch : cm) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    for (const std::string_view lib : {"ws2_32",
                                       "wsock32",
                                       "winhttp",
                                       "wininet",
                                       "curl",
                                       "httpapi",
                                       "websocket",
                                       "ssl",
                                       "execution_api",
                                       "orchestration",
                                       "kill_switch",
                                       "rms",
                                       "xts_sandbox",
                                       "adapter_xts_rest",
                                       "adapter_xts_socketio",
                                       "adapter_recorded_market_data",
                                       "adapter_sim_matcher",
                                       "adapter_system_clock",
                                       "adapter_dhan_market_data",
                                       "adapter_xts_market_data"}) {
        check(cm.find(std::string{"        "} + std::string{lib} + "\n") == std::string::npos,
              "scan: market_data_merge does not link " + std::string{lib});
    }
    for (const std::string_view lib : {"domain_contracts", "market_data_api", "audit_api"}) {
        check(cm.find(std::string{"        "} + std::string{lib} + "\n") != std::string::npos,
              "scan: market_data_merge links " + std::string{lib});
    }

    // Nothing in production includes the merge (only tests use it until a
    // composition root wires it).
    std::size_t scanned = 0;
    for (const auto& dir : {root / "include", root / "src"}) {
        std::error_code ec;
        for (std::filesystem::recursive_directory_iterator it(dir, ec), end; !ec && it != end;
             it.increment(ec)) {
            const auto ext = it->path().extension();
            if (!it->is_regular_file() || (ext != ".hpp" && ext != ".cpp")) {
                continue;
            }
            std::error_code eq;
            if (std::filesystem::equivalent(it->path(), header, eq) ||
                std::filesystem::equivalent(it->path(), source, eq)) {
                continue;
            }
            ++scanned;
            check(read_text(it->path()).find("market_data_merge/") == std::string::npos,
                  "scan: no merge include in " + it->path().string());
        }
        check(!ec, "scan: production tree scanned: " + dir.string());
    }
    check(scanned > 30u, "scan: production sources scanned (" + std::to_string(scanned) + ")");

    // Positive and negative controls.
    check(
        !findings_in("#include <trading_platform/adapters/dhan_market_data_adapter.hpp>\n").empty(),
        "scan: detects an adapter include (positive control)");
    check(!findings_in("#include <chrono>\n").empty() && !findings_in("assert(ok);\n").empty(),
          "scan: detects ambient time and a runtime assert (positive control)");
    check(!findings_in("auto v = Xts{};\n").empty(),
          "scan: detects a venue name (positive control)");
    check(findings_in("static_assert(sizeof(int) == 4);\n").empty(),
          "scan: allows static_assert (negative control)");
}

}  // namespace

int main(int argc, char** argv)
{
    if (argc != 2) {
        std::fprintf(stderr, "usage: dual_feed_market_data_test <repository root>\n");
        return 2;
    }
    const std::filesystem::path root{argv[1]};

    test_config();
    test_first_arrival();
    test_late_values();
    test_invalid_values();
    test_disagreements();
    test_failover_off();
    test_failover_on();
    test_direct_events();
    test_port_rules();
    test_latches();
    test_statistics();
    test_sinks();
    test_end_to_end();
    test_digest();
    test_source_scan(root);

#ifdef NDEBUG
    const bool ndebug_defined = true;
#else
    const bool ndebug_defined = false;
#endif
    std::printf("dual_feed_market_data_test: %d checks, %d failures (NDEBUG %s)\n", g_checks,
                g_failures, ndebug_defined ? "defined" : "not defined");
    return g_failures == 0 ? 0 : 1;
}
