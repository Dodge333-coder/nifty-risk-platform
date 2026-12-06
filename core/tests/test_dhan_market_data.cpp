// Tests for the offline DhanHQ v2 market-data feed adapter (TPLAT-063;
// ADR-0003 Addendum 1; ADR-0004 E1-E4 and Addendum 1): configuration checks;
// little-endian packet decoding (Ticker, Quote, Full, Disconnect; header
// fields; unread fields ignored) with exact lengths (short packets, trailing
// bytes, and wrong length fields refused; every response code without a
// hypothesis refused); binary32 prices (exact conversion, half-away rounding,
// NaN, infinities, zero, negative zero, negative, subnormal, and out-of-range
// values invalid; every 0.05 tick up to 1000 exact); translation (Ticker and
// Quote emit TRADE, Full emits TRADE, BEST_BID, and BEST_ASK; per-instrument
// feed sequences; exchange and receive times); the market-data port rules
// (subscription, sequence regression, future events, staleness at the limit
// and one nanosecond past it, crossed and locked books, invalid prices flagged
// and the previous price kept); dropped packets (unknown code, length, mode
// mismatch, unmapped key, refused events) counted without latching;
// connection gaps (frames before a connection, disconnect, venue Disconnect
// packet, heartbeat silence at the timeout and one nanosecond past it,
// unannounced reconnect, invalid frame kinds) and fresh data after a gap;
// latches (clock regression, contract identity and feed sequence exhaustion);
// an end-to-end flow through an in-memory mock transport with a frame budget;
// digest determinism; the TPLAT-086 sink (applied events, gaps, and the first
// latch reported; refused and direct events not; digests unchanged with or
// without a sink); the UNCONFIRMED wire citations (well-formed, each decoder
// constant cited with its value); and source scans (no network, host names,
// endpoint paths, ambient time, I/O, threads, randomness, or assert; no string
// literal in the adapter source; no link to an XTS adapter or the recorded
// source).
// Self-contained and offline; no external test framework.
//
// Usage: dhan_market_data_test <repository root>
// The repository root is used only to read the adapter sources. Time comes
// only from a ManualClock; no test opens a socket or resolves a name; every
// exchange segment, security identifier, and price is synthetic. No value is a
// confirmed venue behaviour. The test writes no files. Checks are runtime code
// and are unaffected by NDEBUG (ADR-0002 decision 7).

#include <trading_platform/adapters/dhan_feed_transport_port.hpp>
#include <trading_platform/adapters/dhan_market_data_adapter.hpp>
#include <trading_platform/audit/sha256.hpp>
#include <trading_platform/domain/clock.hpp>
#include <trading_platform/domain/contracts.hpp>
#include <trading_platform/domain/primitives.hpp>
#include <trading_platform/market_data/market_data_port.hpp>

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

namespace ad = trading_platform::adapters;
namespace d = trading_platform::domain;
namespace md = trading_platform::market_data;
namespace w = trading_platform::adapters::dhan_feed_wire;

namespace {

using E = ad::DhanFeedError;
using F = ad::DhanFeedFrameKind;
using O = ad::DhanFrameOutcome;
using K = ad::DhanPacketKind;
using M = ad::DhanFeedMode;
using ME = md::MarketDataError;
using T = d::MarketEventType;

// ---------------------------------------------------------------------------
// Compile-time properties
// ---------------------------------------------------------------------------

// Reported numeric values never move.
static_assert(static_cast<int>(E::CONFIG_INSTRUMENTS_INVALID) == 0);
static_assert(static_cast<int>(E::NOT_CONNECTED) == 6);
static_assert(static_cast<int>(E::HEARTBEAT_TIMEOUT) == 9);
static_assert(static_cast<int>(E::LENGTH_MISMATCH) == 13);
static_assert(static_cast<int>(E::SECURITY_UNMAPPED) == 16);
static_assert(static_cast<int>(E::ADAPTER_FAILED) == 18);
static_assert(ad::dhan_feed_error_count == 19);
static_assert(static_cast<int>(F::CONNECTED) == 0 && static_cast<int>(F::PACKET) == 1 &&
              static_cast<int>(F::HEARTBEAT) == 2 && static_cast<int>(F::DISCONNECTED) == 3);
static_assert(static_cast<int>(O::APPLIED) == 0 && static_cast<int>(O::NO_EVENT) == 1 &&
              static_cast<int>(O::DROPPED) == 2 && static_cast<int>(O::GAP) == 3 &&
              static_cast<int>(O::ADAPTER_FAILED) == 4);
static_assert(static_cast<int>(K::TICKER) == 0 && static_cast<int>(K::QUOTE) == 1 &&
              static_cast<int>(K::FULL) == 2 && static_cast<int>(K::DISCONNECT) == 3);
static_assert(static_cast<int>(M::TICKER) == 0 && static_cast<int>(M::QUOTE) == 1 &&
              static_cast<int>(M::FULL) == 2);
static_assert(static_cast<int>(ad::DhanFeedOpenStatus::STARTED) == 0 &&
              static_cast<int>(ad::DhanFeedOpenStatus::NOT_STARTED) == 1);

template <typename Enum, typename Count> constexpr bool all_named(Count count)
{
    for (Count v = 0; v < count; ++v) {
        if (ad::to_string(static_cast<Enum>(v)) == "INVALID") {
            return false;
        }
    }
    return ad::to_string(static_cast<Enum>(count)) == "INVALID";
}
static_assert(all_named<E>(ad::dhan_feed_error_count));
static_assert(all_named<F>(ad::dhan_feed_frame_kind_count));
static_assert(all_named<O>(ad::dhan_frame_outcome_count));
static_assert(all_named<K>(ad::dhan_packet_kind_count));
static_assert(all_named<M>(ad::dhan_feed_mode_count));
static_assert(all_named<ad::DhanFeedOpenStatus>(ad::dhan_feed_open_status_count));

// The transport is an abstract, polled port whose members cannot throw.
static_assert(std::is_abstract_v<ad::DhanFeedTransportPort>);
static_assert(noexcept(std::declval<ad::DhanFeedTransportPort&>().open(
    std::declval<const ad::DhanFeedSubscription&>())));
static_assert(noexcept(std::declval<ad::DhanFeedTransportPort&>().poll()));
static_assert(noexcept(std::declval<ad::DhanFeedTransportPort&>().close()));
static_assert(std::is_same_v<decltype(std::declval<ad::DhanFeedTransportPort&>().poll()),
                             std::optional<ad::DhanFeedFrame>>);

// The adapter is a market-data port; every entry point is noexcept.
static_assert(std::is_base_of_v<md::MarketDataPort, ad::DhanMarketDataAdapter>);
static_assert(std::is_final_v<ad::DhanMarketDataAdapter>);
static_assert(!std::is_default_constructible_v<ad::DhanMarketDataAdapter>);
static_assert(noexcept(ad::DhanMarketDataAdapter::create(std::declval<ad::DhanMarketDataConfig>(),
                                                         std::declval<const d::Clock&>())));
static_assert(noexcept(std::declval<ad::DhanMarketDataAdapter&>().translate_frame(
    std::declval<const ad::DhanFeedFrame&>())));
static_assert(noexcept(
    std::declval<ad::DhanMarketDataAdapter&>().pump(std::declval<ad::DhanFeedTransportPort&>())));
static_assert(noexcept(std::declval<ad::DhanMarketDataAdapter&>().check_liveness()));
static_assert(noexcept(std::declval<const ad::DhanMarketDataAdapter&>().subscription()));
static_assert(noexcept(ad::decode_packet(std::declval<std::span<const std::uint8_t>>())));
static_assert(noexcept(ad::decode_price(std::uint32_t{0})));

// The packet layout is self-consistent.
static_assert(w::header_size == 8 && w::ticker_size == 16 && w::quote_size == 50 &&
              w::full_size == 162 && w::disconnect_size == 10);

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

std::string describe(const ad::DhanFrameReport& r)
{
    std::string out{ad::to_string(r.outcome)};
    if (r.fault) {
        out += " fault " + std::string{ad::to_string(*r.fault)};
    }
    if (r.error) {
        out += " error " + std::string{md::to_string(*r.error)};
    }
    return out;
}

void expect(const ad::DhanFrameReport& r, O outcome, std::optional<E> fault, std::string_view what)
{
    check(r.outcome == outcome && r.fault == fault,
          std::string{what} + ": want " + std::string{ad::to_string(outcome)} +
              (fault ? " " + std::string{ad::to_string(*fault)} : std::string{}) + ", got " +
              describe(r));
}

// ---------------------------------------------------------------------------
// Fixtures (synthetic keys and prices only)
// ---------------------------------------------------------------------------

constexpr std::int64_t base_ns = 1'700'000'000'000'000'000;
constexpr std::int32_t base_seconds = 1'700'000'000;
constexpr std::int64_t staleness_ns = 2'000'000'000;
constexpr std::int64_t heartbeat_ns = 5'000'000'000;
constexpr std::uint64_t producer = 7;
constexpr std::uint64_t first_contract = 500;
constexpr std::uint64_t first_sequence = 100;

// Synthetic venue keys and the instruments they map to.
constexpr std::uint8_t seg_a = 1;
constexpr std::int32_t sec_a = 1001;
constexpr std::uint64_t inst_a = 11;
constexpr std::uint8_t seg_b = 2;
constexpr std::int32_t sec_b = 2002;
constexpr std::uint64_t inst_b = 22;
constexpr std::uint8_t seg_c = 1;
constexpr std::int32_t sec_c = 3003;
constexpr std::uint64_t inst_c = 33;

d::Timestamp t_at(std::int64_t offset) { return d::Timestamp{base_ns + offset}; }

ad::DhanMarketDataConfig make_config(M mode)
{
    return ad::DhanMarketDataConfig{{{seg_a, sec_a, d::InstrumentId{inst_a}},
                                     {seg_b, sec_b, d::InstrumentId{inst_b}},
                                     {seg_c, sec_c, d::InstrumentId{inst_c}}},
                                    mode,
                                    d::ProducerId{producer},
                                    d::ContractId{first_contract},
                                    d::SequenceNumber{first_sequence},
                                    d::Duration{staleness_ns},
                                    d::Duration{heartbeat_ns},
                                    64};
}

ad::DhanMarketDataAdapter make_adapter(const d::Clock& clock, M mode,
                                       std::optional<ad::DhanMarketDataConfig> config = {})
{
    auto created = ad::DhanMarketDataAdapter::create(config ? *config : make_config(mode), clock);
    if (!created.has_value()) {
        std::fprintf(stderr, "FATAL: fixture adapter refused: %.*s\n",
                     static_cast<int>(ad::to_string(created.error()).size()),
                     ad::to_string(created.error()).data());
        std::abort();
    }
    return std::move(created.value());
}

std::uint32_t bits(float value) { return std::bit_cast<std::uint32_t>(value); }

// Packet builder: little-endian writes into a zeroed buffer.
class Packet {
  public:
    Packet(std::uint8_t code, std::size_t size, std::uint8_t segment, std::int32_t security)
        : bytes_(size, std::uint8_t{0})
    {
        u8(w::header_code_offset, code);
        i16(w::header_length_offset, static_cast<std::int16_t>(size));
        u8(w::header_segment_offset, segment);
        i32(w::header_security_offset, security);
    }

    Packet& u8(std::size_t at, std::uint8_t v)
    {
        bytes_.at(at) = v;
        return *this;
    }
    Packet& u16(std::size_t at, std::uint16_t v)
    {
        bytes_.at(at) = static_cast<std::uint8_t>(v);
        bytes_.at(at + 1) = static_cast<std::uint8_t>(v >> 8);
        return *this;
    }
    Packet& u32(std::size_t at, std::uint32_t v)
    {
        for (std::size_t i = 0; i < 4; ++i) {
            bytes_.at(at + i) = static_cast<std::uint8_t>(v >> (8 * i));
        }
        return *this;
    }
    Packet& i16(std::size_t at, std::int16_t v) { return u16(at, static_cast<std::uint16_t>(v)); }
    Packet& i32(std::size_t at, std::int32_t v) { return u32(at, static_cast<std::uint32_t>(v)); }
    Packet& f32(std::size_t at, float v) { return u32(at, bits(v)); }

    const std::vector<std::uint8_t>& bytes() const { return bytes_; }
    std::vector<std::uint8_t>& bytes() { return bytes_; }

  private:
    std::vector<std::uint8_t> bytes_;
};

Packet ticker(std::uint8_t segment, std::int32_t security, std::uint32_t price_bits,
              std::int32_t seconds = base_seconds)
{
    Packet p{w::code_ticker, w::ticker_size, segment, security};
    p.u32(w::last_price_offset, price_bits).i32(w::ticker_trade_time_offset, seconds);
    return p;
}

Packet quote(std::uint8_t segment, std::int32_t security, std::uint32_t price_bits,
             std::int16_t quantity, std::int32_t seconds = base_seconds)
{
    Packet p{w::code_quote, w::quote_size, segment, security};
    // Unread session statistics are filled with noise: they must not matter.
    for (std::size_t i = w::trade_time_offset + 4; i < w::quote_size; ++i) {
        p.u8(i, 0xEE);
    }
    p.u32(w::last_price_offset, price_bits)
        .i16(w::last_quantity_offset, quantity)
        .i32(w::trade_time_offset, seconds);
    return p;
}

Packet full(std::uint8_t segment, std::int32_t security, std::uint32_t price_bits,
            std::int16_t quantity, std::uint32_t bid_bits, std::int32_t bid_quantity,
            std::uint32_t ask_bits, std::int32_t ask_quantity, std::int32_t seconds = base_seconds)
{
    Packet p{w::code_full, w::full_size, segment, security};
    for (std::size_t i = w::trade_time_offset + 4; i < w::depth_offset; ++i) {
        p.u8(i, 0xEE);
    }
    // Levels two to five carry other values: only level one is read.
    for (std::size_t level = 1; level < w::depth_levels; ++level) {
        const std::size_t at = w::depth_offset + level * w::depth_level_size;
        p.i32(at + w::depth_bid_quantity_offset, 999)
            .i32(at + w::depth_ask_quantity_offset, 999)
            .f32(at + w::depth_bid_price_offset, 1.0f)
            .f32(at + w::depth_ask_price_offset, 9999.0f);
    }
    p.u32(w::last_price_offset, price_bits)
        .i16(w::last_quantity_offset, quantity)
        .i32(w::trade_time_offset, seconds)
        .i32(w::depth_offset + w::depth_bid_quantity_offset, bid_quantity)
        .i32(w::depth_offset + w::depth_ask_quantity_offset, ask_quantity)
        .i16(w::depth_offset + 8, 3)
        .i16(w::depth_offset + 10, 4)
        .u32(w::depth_offset + w::depth_bid_price_offset, bid_bits)
        .u32(w::depth_offset + w::depth_ask_price_offset, ask_bits);
    return p;
}

Packet venue_disconnect(std::int16_t reason)
{
    Packet p{w::code_disconnect, w::disconnect_size, 0, 0};
    p.i16(w::disconnect_reason_offset, reason);
    return p;
}

ad::DhanFeedFrame connected() { return ad::DhanFeedFrame{F::CONNECTED, {}}; }
ad::DhanFeedFrame heartbeat() { return ad::DhanFeedFrame{F::HEARTBEAT, {}}; }
ad::DhanFeedFrame disconnected() { return ad::DhanFeedFrame{F::DISCONNECTED, {}}; }
ad::DhanFeedFrame frame(const Packet& p) { return ad::DhanFeedFrame{F::PACKET, p.bytes()}; }

d::Price price_of(std::int64_t units) { return d::Price::from_units(units); }

// Price units of a float, as decoded.
std::int64_t units_of(float value)
{
    const auto p = ad::decode_price(bits(value));
    return p ? p->units() : -1;
}

// An adapter with every fixture instrument subscribed and a connection open.
struct Rig {
    d::ManualClock clock{t_at(0)};
    ad::DhanMarketDataAdapter adapter;

    explicit Rig(M mode, std::optional<ad::DhanMarketDataConfig> config = {})
        : adapter{make_adapter(clock, mode, std::move(config))}
    {
        check(!adapter.subscribe(d::InstrumentId{inst_a}).has_value() &&
                  !adapter.subscribe(d::InstrumentId{inst_b}).has_value() &&
                  !adapter.subscribe(d::InstrumentId{inst_c}).has_value(),
              "rig: subscribed");
        expect(adapter.translate_frame(connected()), O::NO_EVENT, std::nullopt, "rig: connected");
    }

    void at(std::int64_t offset) { clock.set_time(t_at(offset)); }

    md::MarketStateResult snap(std::uint64_t instrument)
    {
        return adapter.snapshot(d::InstrumentId{instrument});
    }
};

// ---------------------------------------------------------------------------
// Configuration
// ---------------------------------------------------------------------------

void expect_config(ad::DhanMarketDataConfig config, E want, std::string_view what)
{
    const d::ManualClock clock{t_at(0)};
    const auto r = ad::DhanMarketDataAdapter::create(std::move(config), clock);
    check(!r.has_value() && r.error() == want,
          "config: " + std::string{what} + " is " + std::string{ad::to_string(want)});
}

void test_config()
{
    const d::ManualClock clock{t_at(0)};
    check(ad::DhanMarketDataAdapter::create(make_config(M::FULL), clock).has_value(),
          "config: the fixture is accepted");

    auto c = make_config(M::TICKER);
    c.instruments.clear();
    expect_config(c, E::CONFIG_INSTRUMENTS_INVALID, "an empty table");
    c = make_config(M::TICKER);
    c.instruments.push_back({seg_a, sec_a, d::InstrumentId{99}});
    expect_config(c, E::CONFIG_INSTRUMENTS_INVALID, "a venue key listed twice");
    c = make_config(M::TICKER);
    c.instruments.push_back({9, 9009, d::InstrumentId{inst_a}});
    expect_config(c, E::CONFIG_INSTRUMENTS_INVALID, "an instrument listed twice");
    c = make_config(M::TICKER);
    c.instruments.push_back({9, 0, d::InstrumentId{99}});
    expect_config(c, E::CONFIG_INSTRUMENTS_INVALID, "a zero security ID");
    c = make_config(M::TICKER);
    c.instruments.push_back({9, -5, d::InstrumentId{99}});
    expect_config(c, E::CONFIG_INSTRUMENTS_INVALID, "a negative security ID");
    c = make_config(M::TICKER);
    c.instruments.push_back({9, 9009, d::InstrumentId{0}});
    expect_config(c, E::CONFIG_INSTRUMENTS_INVALID, "an invalid instrument");
    c = make_config(M::TICKER);
    c.instruments.push_back({seg_b, sec_a, d::InstrumentId{99}});
    check(ad::DhanMarketDataAdapter::create(c, clock).has_value(),
          "config: the same security ID in another segment is a different key");
    c = make_config(M::TICKER);
    c.instruments.resize(ad::max_dhan_instruments + 1,
                         ad::DhanInstrumentMapping{0, 1, d::InstrumentId{1}});
    expect_config(c, E::CONFIG_INSTRUMENTS_INVALID, "too many entries");

    c = make_config(M::TICKER);
    c.mode = static_cast<M>(3);
    expect_config(c, E::CONFIG_MODE_INVALID, "a mode outside the enum");
    c = make_config(M::TICKER);
    c.producer = d::ProducerId{0};
    expect_config(c, E::CONFIG_IDENTITY_INVALID, "a zero producer");
    c = make_config(M::TICKER);
    c.first_contract_id = d::ContractId{0};
    expect_config(c, E::CONFIG_IDENTITY_INVALID, "a zero first contract ID");
    c = make_config(M::TICKER);
    c.first_sequence = d::SequenceNumber{0};
    expect_config(c, E::CONFIG_IDENTITY_INVALID, "a zero first sequence");
    c = make_config(M::TICKER);
    c.max_staleness = d::Duration{-1};
    expect_config(c, E::CONFIG_STALENESS_INVALID, "a negative staleness limit");
    c = make_config(M::TICKER);
    c.max_staleness = d::Duration{0};
    check(ad::DhanMarketDataAdapter::create(c, clock).has_value(),
          "config: a zero staleness limit is accepted");
    c = make_config(M::TICKER);
    c.heartbeat_timeout = d::Duration{0};
    expect_config(c, E::CONFIG_HEARTBEAT_INVALID, "a zero heartbeat timeout");
    c = make_config(M::TICKER);
    c.heartbeat_timeout = d::Duration{-1};
    expect_config(c, E::CONFIG_HEARTBEAT_INVALID, "a negative heartbeat timeout");
    c = make_config(M::TICKER);
    c.max_frames_per_pump = 0;
    expect_config(c, E::CONFIG_FRAME_LIMIT_INVALID, "a zero frame budget");
    c = make_config(M::TICKER);
    c.max_frames_per_pump = ad::max_dhan_frames_per_pump + 1;
    expect_config(c, E::CONFIG_FRAME_LIMIT_INVALID, "a frame budget above the limit");
    c = make_config(M::TICKER);
    c.max_frames_per_pump = ad::max_dhan_frames_per_pump;
    check(ad::DhanMarketDataAdapter::create(c, clock).has_value(),
          "config: the largest frame budget is accepted");

    // The subscription lists the mode and every venue key in table order.
    auto adapter = make_adapter(clock, M::QUOTE);
    const auto s = adapter.subscription();
    check(s.has_value() && s->mode == M::QUOTE && s->instruments.size() == 3 &&
              s->instruments[0] == ad::DhanFeedInstrument{seg_a, sec_a} &&
              s->instruments[1] == ad::DhanFeedInstrument{seg_b, sec_b} &&
              s->instruments[2] == ad::DhanFeedInstrument{seg_c, sec_c},
          "config: the subscription value");
    check(!adapter.connected(), "config: building the subscription does not connect");
}

// ---------------------------------------------------------------------------
// Decoding
// ---------------------------------------------------------------------------

void test_decode_layout()
{
    // Hand-written bytes: little-endian header and payload.
    const std::vector<std::uint8_t> raw{0x02, 0x10, 0x00, 0x01, 0x04, 0x03, 0x02, 0x01,
                                        0x00, 0x00, 0xC8, 0x42, 0x00, 0xF1, 0x53, 0x65};
    const auto r = ad::decode_packet(raw);
    check(r.has_value(), "decode: hand-written ticker");
    if (r.has_value()) {
        const ad::DhanPacket& p = r.value();
        check(p.kind == K::TICKER && p.exchange_segment == 1 && p.security_id == 0x01020304 &&
                  p.last_price == price_of(1'000'000) && p.trade_time_seconds == base_seconds &&
                  p.last_quantity == d::Quantity{0} && !p.best_bid && !p.best_ask &&
                  p.disconnect_reason == 0,
              "decode: little-endian fields (security 0x01020304, price 100.0000)");
    }

    const auto q = ad::decode_packet(quote(seg_b, sec_b, bits(245.35f), 75, 42).bytes());
    check(q.has_value() && q.value().kind == K::QUOTE && q.value().exchange_segment == seg_b &&
              q.value().security_id == sec_b && q.value().last_price == price_of(2'453'500) &&
              q.value().last_quantity == d::Quantity{75} && q.value().trade_time_seconds == 42 &&
              !q.value().best_bid && !q.value().best_ask,
          "decode: quote fields; session statistics ignored");

    const auto f = ad::decode_packet(
        full(seg_c, sec_c, bits(100.5f), 10, bits(100.25f), 400, bits(100.75f), 600).bytes());
    check(f.has_value() && f.value().kind == K::FULL && f.value().security_id == sec_c &&
              f.value().last_price == price_of(1'005'000) &&
              f.value().last_quantity == d::Quantity{10} &&
              f.value().best_bid == price_of(1'002'500) &&
              f.value().best_bid_quantity == d::Quantity{400} &&
              f.value().best_ask == price_of(1'007'500) &&
              f.value().best_ask_quantity == d::Quantity{600},
          "decode: full fields from depth level one only");

    const auto x = ad::decode_packet(venue_disconnect(805).bytes());
    check(x.has_value() && x.value().kind == K::DISCONNECT && x.value().disconnect_reason == 805 &&
              !x.value().last_price,
          "decode: disconnect reason");

    // Signed fields: negative quantity and security ID decode as negative.
    const auto n = ad::decode_packet(quote(seg_a, -1, bits(1.0f), -3).bytes());
    check(n.has_value() && n.value().security_id == -1 &&
              n.value().last_quantity == d::Quantity{-3},
          "decode: signed fields keep their sign");
    const auto big = ad::decode_packet(quote(seg_a, sec_a, bits(1.0f), 32767).bytes());
    check(big.has_value() && big.value().last_quantity == d::Quantity{32767},
          "decode: largest quantity");
}

void test_decode_lengths()
{
    const std::vector<std::uint8_t> ticker_bytes = ticker(seg_a, sec_a, bits(1.0f)).bytes();
    for (std::size_t n = 0; n < w::header_size; ++n) {
        const auto r = ad::decode_packet(std::span<const std::uint8_t>{ticker_bytes.data(), n});
        check(!r.has_value() && r.error() == E::PACKET_TOO_SHORT,
              "decode: " + std::to_string(n) + " bytes is too short");
    }

    const std::vector<Packet> packets{
        ticker(seg_a, sec_a, bits(1.0f)), quote(seg_a, sec_a, bits(1.0f), 1),
        full(seg_a, sec_a, bits(1.0f), 1, bits(1.0f), 1, bits(2.0f), 1), venue_disconnect(1)};
    for (const Packet& p : packets) {
        const std::size_t size = p.bytes().size();
        const std::string name = std::to_string(size) + "-byte packet";
        check(ad::decode_packet(p.bytes()).has_value(), "decode: " + name + " accepted");

        // Truncated: the length field still says the full size.
        for (std::size_t n = w::header_size; n < size; ++n) {
            const auto r = ad::decode_packet(std::span<const std::uint8_t>{p.bytes().data(), n});
            check(!r.has_value() && r.error() == E::LENGTH_MISMATCH,
                  "decode: " + name + " truncated to " + std::to_string(n));
        }
        // Truncated with a matching length field: still not the kind's size.
        Packet shorter = p;
        shorter.bytes().pop_back();
        shorter.i16(w::header_length_offset, static_cast<std::int16_t>(size - 1));
        const auto s = ad::decode_packet(shorter.bytes());
        check(!s.has_value() && s.error() == E::LENGTH_MISMATCH,
              "decode: " + name + " one byte short with a matching length field");
        // Trailing bytes, with and without a matching length field.
        Packet longer = p;
        longer.bytes().push_back(0);
        const auto t = ad::decode_packet(longer.bytes());
        check(!t.has_value() && t.error() == E::LENGTH_MISMATCH,
              "decode: " + name + " with a trailing byte");
        longer.i16(w::header_length_offset, static_cast<std::int16_t>(size + 1));
        const auto u = ad::decode_packet(longer.bytes());
        check(!u.has_value() && u.error() == E::LENGTH_MISMATCH,
              "decode: " + name + " with a trailing byte and a matching length field");
        // A wrong length field on an exact packet.
        for (const std::int16_t bad :
             {static_cast<std::int16_t>(size - 1), static_cast<std::int16_t>(size + 1),
              std::int16_t{0}, std::int16_t{-1}, std::numeric_limits<std::int16_t>::min()}) {
            Packet wrong = p;
            wrong.i16(w::header_length_offset, bad);
            const auto v = ad::decode_packet(wrong.bytes());
            check(!v.has_value() && v.error() == E::LENGTH_MISMATCH,
                  "decode: " + name + " with length field " + std::to_string(bad));
        }
    }

    // Every response code without a hypothesis is refused, whatever the size.
    const std::set<int> known{w::code_ticker, w::code_quote, w::code_full, w::code_disconnect};
    int unknown = 0;
    for (int code = 0; code < 256; ++code) {
        for (const std::size_t size : {w::ticker_size, w::quote_size, w::full_size}) {
            Packet p{static_cast<std::uint8_t>(code), size, seg_a, sec_a};
            p.f32(w::last_price_offset, 1.0f);
            const auto r = ad::decode_packet(p.bytes());
            if (known.contains(code)) {
                const bool fits = (code == w::code_ticker && size == w::ticker_size) ||
                                  (code == w::code_quote && size == w::quote_size) ||
                                  (code == w::code_full && size == w::full_size);
                check(fits ? r.has_value() : !r.has_value() && r.error() == E::LENGTH_MISMATCH,
                      "decode: code " + std::to_string(code) + " at size " + std::to_string(size));
            } else {
                ++unknown;
                check(!r.has_value() && r.error() == E::CODE_UNKNOWN,
                      "decode: code " + std::to_string(code) + " is unknown");
            }
        }
    }
    check(unknown == 252 * 3, "decode: 252 unknown codes at three sizes");
}

void test_prices()
{
    check(units_of(245.35f) == 2'453'500, "price: 245.35");
    check(units_of(100.0f) == 1'000'000, "price: 100");
    check(units_of(0.05f) == 500, "price: 0.05");
    // Exact halves round away from zero: 1/32 = 312.5 units, 3/32 = 937.5.
    check(units_of(0.03125f) == 313 && units_of(0.09375f) == 938, "price: halves round up");
    // Below half a unit rounds to zero, which is not a positive price: the
    // float nearest 0.00004 is 0.4 units, and the float nearest 0.00005 is
    // just below half a unit. The float nearest 0.00006 rounds to one unit.
    check(units_of(0.00004f) == -1, "price: 0.4 units is not positive");
    check(units_of(0.00005f) == -1, "price: just below half a unit is not positive");
    check(units_of(0.00006f) == 1, "price: 0.6 units rounds to one unit");
    check(units_of(0.0f) == -1 && units_of(-0.0f) == -1, "price: zero and negative zero invalid");
    check(units_of(-1.0f) == -1 && units_of(-245.35f) == -1, "price: negative invalid");
    check(!ad::decode_price(0x7FC00000u) && !ad::decode_price(0xFFC00000u) &&
              !ad::decode_price(0x7F800001u),
          "price: NaNs invalid");
    check(!ad::decode_price(0x7F800000u) && !ad::decode_price(0xFF800000u),
          "price: infinities invalid");
    check(!ad::decode_price(0x00000001u) && !ad::decode_price(0x007FFFFFu),
          "price: subnormals round to zero and are invalid");
    check(!ad::decode_price(bits(std::numeric_limits<float>::max())),
          "price: largest float invalid");
    // 2^49 fits (5.6e18 units); 2^50 does not (1.1e19 > 2^63).
    check(units_of(562'949'953'421'312.0f) == 5'629'499'534'213'120'000,
          "price: 2^49 converts exactly");
    check(units_of(1'125'899'906'842'624.0f) == -1, "price: 2^50 is out of range");
    // Every 0.05 tick up to 1000.00 is exact (binary32 error stays under half
    // a unit in this range).
    int exact = 0;
    for (std::int64_t tick = 1; tick <= 20'000; ++tick) {
        const auto value = static_cast<float>(static_cast<double>(tick) / 20.0);
        exact += units_of(value) == tick * 500 ? 1 : 0;
    }
    check(exact == 20'000,
          "price: every 0.05 tick up to 1000 is exact (" + std::to_string(exact) + ")");
}

// ---------------------------------------------------------------------------
// Translation and port rules
// ---------------------------------------------------------------------------

void test_translation()
{
    // Ticker: one TRADE with size 0, valid on price alone.
    {
        Rig r{M::TICKER};
        r.at(10);
        const auto rep = r.adapter.translate_frame(frame(ticker(seg_a, sec_a, bits(245.35f))));
        expect(rep, O::APPLIED, std::nullopt, "ticker");
        check(rep.events_applied == 1 && rep.events_dropped == 0, "ticker: one event");
        const auto s = r.snap(inst_a);
        check(s.has_value() && s.value().last_valid_price() == std::optional{price_of(2'453'500)} &&
                  s.value().validity().all_valid() && s.value().age() == d::Duration{0},
              "ticker: a valid trade price");
        check(r.snap(inst_b).has_value() == false && r.snap(inst_b).error() == ME::NO_DATA,
              "ticker: other instruments have no data");
    }
    // Quote: one TRADE with its quantity.
    {
        Rig r{M::QUOTE};
        const auto rep = r.adapter.translate_frame(frame(quote(seg_b, sec_b, bits(50.5f), 25)));
        expect(rep, O::APPLIED, std::nullopt, "quote");
        check(rep.events_applied == 1, "quote: one event (no bid or ask in a quote)");
        const auto s = r.snap(inst_b);
        check(s.has_value() && s.value().last_valid_price() == std::optional{price_of(505'000)} &&
                  s.value().validity().all_valid(),
              "quote: a valid trade price");
    }
    // Full: TRADE, BEST_BID, and BEST_ASK.
    {
        Rig r{M::FULL};
        const auto rep = r.adapter.translate_frame(
            frame(full(seg_c, sec_c, bits(100.5f), 10, bits(100.25f), 400, bits(100.75f), 600)));
        expect(rep, O::APPLIED, std::nullopt, "full");
        check(rep.events_applied == 3, "full: three events");
        const auto s = r.snap(inst_c);
        check(s.has_value() && s.value().validity().all_valid(), "full: valid and not crossed");
        // Locked and crossed books.
        check(r.adapter
                      .translate_frame(frame(
                          full(seg_c, sec_c, bits(100.5f), 10, bits(100.5f), 1, bits(100.5f), 1)))
                      .outcome == O::APPLIED,
              "full: locked book applied");
        check(!r.snap(inst_c).value().validity().not_crossed, "full: a locked book is crossed");
        check(r.adapter
                      .translate_frame(frame(
                          full(seg_c, sec_c, bits(100.5f), 10, bits(101.0f), 1, bits(100.0f), 1)))
                      .outcome == O::APPLIED,
              "full: crossed book applied");
        check(!r.snap(inst_c).value().validity().not_crossed, "full: a crossed book");
        // An empty bid side (price zero) flags the bid slot invalid.
        check(r.adapter
                      .translate_frame(frame(
                          full(seg_c, sec_c, bits(100.5f), 10, bits(0.0f), 0, bits(100.75f), 5)))
                      .outcome == O::APPLIED,
              "full: empty bid applied");
        const auto e = r.snap(inst_c);
        check(!e.value().validity().price_valid, "full: an empty side is invalid (fail closed)");
    }
    // Invalid prices flag the trade slot and keep the previous price.
    {
        Rig r{M::QUOTE};
        check(r.adapter.translate_frame(frame(quote(seg_a, sec_a, bits(10.0f), 1))).outcome ==
                  O::APPLIED,
              "invalid: first price");
        for (const std::uint32_t bad : {0x7FC00000u, 0x7F800000u, 0xFF800000u, bits(0.0f),
                                        bits(-10.0f), bits(std::numeric_limits<float>::max())}) {
            check(r.adapter.translate_frame(frame(quote(seg_a, sec_a, bad, 1))).outcome ==
                      O::APPLIED,
                  "invalid: the event still reaches the state");
            const auto s = r.snap(inst_a);
            check(s.has_value() && !s.value().validity().price_valid &&
                      s.value().last_valid_price() == std::optional{price_of(100'000)},
                  "invalid: flagged, previous price kept");
            check(r.adapter.translate_frame(frame(quote(seg_a, sec_a, bits(10.0f), 1))).outcome ==
                      O::APPLIED,
                  "invalid: recovered");
            check(r.snap(inst_a).value().validity().price_valid,
                  "invalid: a valid price clears it");
        }
        // A negative quantity is invalid; zero is not.
        (void)r.adapter.translate_frame(frame(quote(seg_a, sec_a, bits(11.0f), -1)));
        check(!r.snap(inst_a).value().validity().price_valid, "invalid: negative quantity");
        (void)r.adapter.translate_frame(frame(quote(seg_a, sec_a, bits(11.0f), 0)));
        check(r.snap(inst_a).value().validity().price_valid &&
                  r.snap(inst_a).value().last_valid_price() == std::optional{price_of(110'000)},
              "invalid: zero quantity is valid");
    }
}

void test_port_rules()
{
    Rig r{M::TICKER};
    check(r.adapter.subscribe(d::InstrumentId{0}) == ME::INVALID_INSTRUMENT,
          "port: invalid instrument");
    check(r.adapter.subscribe(d::InstrumentId{inst_a}) == ME::ALREADY_SUBSCRIBED,
          "port: already subscribed");
    check(r.snap(0).error() == ME::INVALID_INSTRUMENT &&
              r.snap(999).error() == ME::NOT_SUBSCRIBED && r.snap(inst_a).error() == ME::NO_DATA,
          "port: snapshot errors");

    // Staleness: at the limit fresh, one nanosecond past it stale.
    (void)r.adapter.translate_frame(frame(ticker(seg_a, sec_a, bits(10.0f))));
    r.at(staleness_ns);
    (void)r.adapter.translate_frame(heartbeat());
    check(r.snap(inst_a).value().validity().price_valid &&
              r.snap(inst_a).value().age() == d::Duration{staleness_ns},
          "port: fresh at the staleness limit");
    r.at(staleness_ns + 1);
    const auto stale = r.snap(inst_a);
    check(!stale.value().validity().price_valid && stale.value().validity().in_sequence &&
              stale.value().last_valid_price() == std::optional{price_of(100'000)},
          "port: stale one nanosecond past the limit, price kept");

    // on_event: feed-sequence regression and future events.
    const auto header = d::ContractHeader::create(d::ContractId{9'000}, d::ProducerId{99},
                                                  d::SequenceNumber{1}, t_at(staleness_ns + 1));
    const auto old =
        d::MarketEvent::create(header.value(), d::InstrumentId{inst_a}, T::TRADE, price_of(1),
                               d::Quantity{1}, t_at(0), t_at(0), d::SequenceNumber{1});
    check(r.adapter.on_event(old.value()) == ME::SEQUENCE_REGRESSION,
          "port: a feed sequence at or below the last one regresses");
    check(!r.snap(inst_a).value().validity().in_sequence, "port: regression marks out of sequence");
    const auto future = d::MarketEvent::create(header.value(), d::InstrumentId{inst_a}, T::TRADE,
                                               price_of(1), d::Quantity{1}, t_at(0),
                                               t_at(staleness_ns + 2), d::SequenceNumber{5});
    check(r.adapter.on_event(future.value()) == ME::FUTURE_EVENT, "port: future event dropped");
    const auto unknown_type =
        d::MarketEvent::create(header.value(), d::InstrumentId{inst_a}, static_cast<T>(7),
                               price_of(1), d::Quantity{1}, t_at(0), t_at(0), d::SequenceNumber{6});
    check(r.adapter.on_event(unknown_type.value()) == ME::RECORD_MALFORMED,
          "port: unknown event type refused");
    // A packet continues after the last applied feed sequence.
    (void)r.adapter.translate_frame(frame(ticker(seg_a, sec_a, bits(12.0f))));
    check(r.snap(inst_a).value().validity().in_sequence &&
              r.snap(inst_a).value().last_valid_price() == std::optional{price_of(120'000)},
          "port: the feed resumes in sequence");

    // Snapshots carry consecutive identities from the configured producer.
    Rig q{M::TICKER};
    (void)q.adapter.translate_frame(frame(ticker(seg_a, sec_a, bits(1.0f))));
    const auto s1 = q.snap(inst_a);
    const auto s2 = q.snap(inst_a);
    check(s1.value().header().producer() == d::ProducerId{producer} &&
              s1.value().header().id() == d::ContractId{first_contract + 1} &&
              s1.value().header().sequence() == d::SequenceNumber{first_sequence + 1} &&
              s2.value().header().id() == d::ContractId{first_contract + 2} &&
              s2.value().header().sequence() == d::SequenceNumber{first_sequence + 2},
          "port: event then snapshots take consecutive identities");
    check(q.adapter.events_applied() == 1 && q.adapter.events_dropped() == 0,
          "port: event counters");
}

void test_feed_sequence_and_times()
{
    // The feed sequence is per instrument; a Full packet takes three in a row.
    Rig r{M::FULL};
    const auto pkt = [](std::uint8_t seg, std::int32_t sec, std::int32_t seconds) {
        return frame(full(seg, sec, bits(10.0f), 1, bits(9.5f), 1, bits(10.5f), 1, seconds));
    };
    check(r.adapter.translate_frame(pkt(seg_a, sec_a, 1)).events_applied == 3 &&
              r.adapter.translate_frame(pkt(seg_b, sec_b, 2)).events_applied == 3 &&
              r.adapter.translate_frame(pkt(seg_a, sec_a, 3)).events_applied == 3,
          "sequence: three packets applied");
    // Feed sequences 1-3 then 4-6 for A; 1-3 for B: an event with feed
    // sequence 6 now regresses for A, and 4 is next for B.
    const auto header = d::ContractHeader::create(d::ContractId{9'000}, d::ProducerId{99},
                                                  d::SequenceNumber{1}, t_at(0));
    const auto at6 =
        d::MarketEvent::create(header.value(), d::InstrumentId{inst_a}, T::TRADE, price_of(100'000),
                               d::Quantity{1}, t_at(0), t_at(0), d::SequenceNumber{6});
    check(r.adapter.on_event(at6.value()) == ME::SEQUENCE_REGRESSION,
          "sequence: instrument A used 1-6");
    const auto at7 =
        d::MarketEvent::create(header.value(), d::InstrumentId{inst_a}, T::TRADE, price_of(100'000),
                               d::Quantity{1}, t_at(0), t_at(0), d::SequenceNumber{7});
    check(!r.adapter.on_event(at7.value()).has_value(), "sequence: 7 is next for A");
    const auto b3 =
        d::MarketEvent::create(header.value(), d::InstrumentId{inst_b}, T::TRADE, price_of(100'000),
                               d::Quantity{1}, t_at(0), t_at(0), d::SequenceNumber{3});
    check(r.adapter.on_event(b3.value()) == ME::SEQUENCE_REGRESSION,
          "sequence: instrument B used 1-3");

    // An unsubscribed but mapped instrument: every event refused, not latched.
    d::ManualClock clock{t_at(0)};
    auto a = make_adapter(clock, M::FULL);
    (void)a.subscribe(d::InstrumentId{inst_a});
    (void)a.translate_frame(connected());
    const auto rep = a.translate_frame(pkt(seg_b, sec_b, 1));
    expect(rep, O::DROPPED, E::EVENT_REFUSED, "sequence: unsubscribed instrument");
    check(rep.events_dropped == 3 && rep.error == ME::NOT_SUBSCRIBED && !a.failed() &&
              a.count(E::EVENT_REFUSED) == 1,
          "sequence: three refusals, first error reported, no latch");
    check(a.translate_frame(pkt(seg_a, sec_a, 1)).outcome == O::APPLIED,
          "sequence: the adapter continues");

    // Exchange time is the trade time in seconds; receive time and age come
    // from the clock (staleness is judged on receive time, not venue time).
    Rig t{M::TICKER};
    t.at(1'000);
    (void)t.adapter.translate_frame(frame(ticker(seg_a, sec_a, bits(1.0f), 5)));
    t.at(1'500);
    const auto s = t.snap(inst_a);
    check(s.value().age() == d::Duration{500} && s.value().as_of() == t_at(1'500),
          "times: age from the receive time, not the venue trade time");
}

void test_dropped_packets()
{
    Rig r{M::TICKER};
    (void)r.adapter.translate_frame(frame(ticker(seg_a, sec_a, bits(10.0f))));
    const auto before = r.snap(inst_a);

    expect(r.adapter.translate_frame(frame(quote(seg_a, sec_a, bits(99.0f), 1))), O::DROPPED,
           E::MODE_MISMATCH, "drop: a quote in ticker mode");
    expect(r.adapter.translate_frame(
               frame(full(seg_a, sec_a, bits(99.0f), 1, bits(1.0f), 1, bits(2.0f), 1))),
           O::DROPPED, E::MODE_MISMATCH, "drop: a full packet in ticker mode");
    expect(r.adapter.translate_frame(frame(ticker(seg_a, 4004, bits(99.0f)))), O::DROPPED,
           E::SECURITY_UNMAPPED, "drop: an unmapped security ID");
    expect(r.adapter.translate_frame(frame(ticker(seg_b, sec_a, bits(99.0f)))), O::DROPPED,
           E::SECURITY_UNMAPPED, "drop: a known security ID in another segment");
    expect(r.adapter.translate_frame(frame(ticker(seg_a, -sec_a, bits(99.0f)))), O::DROPPED,
           E::SECURITY_UNMAPPED, "drop: a negative security ID");
    Packet unknown{6, w::ticker_size, seg_a, sec_a};
    expect(r.adapter.translate_frame(frame(unknown)), O::DROPPED, E::CODE_UNKNOWN,
           "drop: an unknown code");
    Packet trailing = ticker(seg_a, sec_a, bits(99.0f));
    trailing.bytes().push_back(0);
    expect(r.adapter.translate_frame(frame(trailing)), O::DROPPED, E::LENGTH_MISMATCH,
           "drop: trailing garbage");
    expect(r.adapter.translate_frame(ad::DhanFeedFrame{F::PACKET, {0x02, 0x10}}), O::DROPPED,
           E::PACKET_TOO_SHORT, "drop: a short packet");

    // Each mode accepts only its own packet kind.
    Rig q{M::QUOTE};
    expect(q.adapter.translate_frame(frame(ticker(seg_a, sec_a, bits(99.0f)))), O::DROPPED,
           E::MODE_MISMATCH, "drop: a ticker in quote mode");
    expect(q.adapter.translate_frame(
               frame(full(seg_a, sec_a, bits(99.0f), 1, bits(1.0f), 1, bits(2.0f), 1))),
           O::DROPPED, E::MODE_MISMATCH, "drop: a full packet in quote mode");
    Rig f{M::FULL};
    expect(f.adapter.translate_frame(frame(quote(seg_a, sec_a, bits(99.0f), 1))), O::DROPPED,
           E::MODE_MISMATCH, "drop: a quote in full mode");

    const auto after = r.snap(inst_a);
    check(!r.adapter.failed() && r.adapter.connected() && after.has_value() &&
              after.value().last_valid_price() == before.value().last_valid_price() &&
              after.value().validity() == before.value().validity(),
          "drop: nothing applied, nothing latched");
    check(r.adapter.count(E::MODE_MISMATCH) == 2 && r.adapter.count(E::SECURITY_UNMAPPED) == 3 &&
              r.adapter.count(E::CODE_UNKNOWN) == 1 && r.adapter.count(E::LENGTH_MISMATCH) == 1 &&
              r.adapter.count(E::PACKET_TOO_SHORT) == 1 && r.adapter.events_applied() == 1,
          "drop: counted by reason");
    check(r.adapter.count(static_cast<E>(200)) == 0, "drop: an unknown reason counts zero");
}

// ---------------------------------------------------------------------------
// Connection gaps
// ---------------------------------------------------------------------------

void test_gaps()
{
    // Frames before a connection.
    {
        d::ManualClock clock{t_at(0)};
        auto a = make_adapter(clock, M::TICKER);
        (void)a.subscribe(d::InstrumentId{inst_a});
        expect(a.translate_frame(frame(ticker(seg_a, sec_a, bits(1.0f)))), O::DROPPED,
               E::NOT_CONNECTED, "gap: a packet before a connection");
        expect(a.translate_frame(heartbeat()), O::DROPPED, E::NOT_CONNECTED,
               "gap: a keep-alive before a connection");
        expect(a.check_liveness(), O::DROPPED, E::NOT_CONNECTED, "gap: liveness while closed");
        check(a.snapshot(d::InstrumentId{inst_a}).error() == ME::NO_DATA, "gap: nothing applied");
        // An event injected directly is applied, but never valid while closed.
        const auto h = d::ContractHeader::create(d::ContractId{9'000}, d::ProducerId{99},
                                                 d::SequenceNumber{1}, t_at(0));
        const auto ev =
            d::MarketEvent::create(h.value(), d::InstrumentId{inst_a}, T::TRADE, price_of(10),
                                   d::Quantity{1}, t_at(0), t_at(0), d::SequenceNumber{1});
        check(!a.on_event(ev.value()).has_value() &&
                  !a.snapshot(d::InstrumentId{inst_a}).value().validity().price_valid,
              "gap: no valid price while not connected");
    }
    // Disconnect, then fresh data after the next connection.
    {
        Rig r{M::TICKER};
        (void)r.adapter.translate_frame(frame(ticker(seg_a, sec_a, bits(10.0f))));
        (void)r.adapter.translate_frame(frame(ticker(seg_b, sec_b, bits(20.0f))));
        expect(r.adapter.translate_frame(disconnected()), O::GAP, E::DISCONNECTED,
               "gap: disconnect");
        check(!r.adapter.connected() && r.adapter.gaps() == 1 &&
                  r.adapter.awaiting_fresh_data(d::InstrumentId{inst_a}) &&
                  r.adapter.awaiting_fresh_data(d::InstrumentId{inst_b}) &&
                  r.adapter.awaiting_fresh_data(d::InstrumentId{inst_c}),
              "gap: every instrument awaits fresh data");
        expect(r.adapter.translate_frame(frame(ticker(seg_a, sec_a, bits(11.0f)))), O::DROPPED,
               E::NOT_CONNECTED, "gap: a packet after the disconnect");
        const auto closed = r.snap(inst_a);
        check(!closed.value().validity().price_valid && !closed.value().validity().in_sequence &&
                  closed.value().last_valid_price() == std::optional{price_of(100'000)},
              "gap: invalid and out of sequence, last price kept");
        expect(r.adapter.translate_frame(connected()), O::NO_EVENT, std::nullopt, "gap: reconnect");
        check(!r.snap(inst_a).value().validity().price_valid &&
                  !r.snap(inst_a).value().validity().in_sequence,
              "gap: still awaiting fresh data after reconnecting");
        // An injected event never ends the wait.
        const auto h = d::ContractHeader::create(d::ContractId{9'000}, d::ProducerId{99},
                                                 d::SequenceNumber{1}, t_at(0));
        const auto ev =
            d::MarketEvent::create(h.value(), d::InstrumentId{inst_a}, T::TRADE, price_of(10),
                                   d::Quantity{1}, t_at(0), t_at(0), d::SequenceNumber{50});
        check(!r.adapter.on_event(ev.value()).has_value() &&
                  r.adapter.awaiting_fresh_data(d::InstrumentId{inst_a}) &&
                  !r.snap(inst_a).value().validity().in_sequence,
              "gap: on_event does not end the wait");
        (void)r.adapter.translate_frame(frame(ticker(seg_a, sec_a, bits(12.0f))));
        const auto fresh = r.snap(inst_a);
        check(fresh.value().validity().all_valid() &&
                  fresh.value().last_valid_price() == std::optional{price_of(120'000)} &&
                  !r.adapter.awaiting_fresh_data(d::InstrumentId{inst_a}),
              "gap: fresh data ends the wait");
        check(!r.snap(inst_b).value().validity().price_valid &&
                  r.adapter.awaiting_fresh_data(d::InstrumentId{inst_b}),
              "gap: per instrument: B still waits");
        check(r.adapter.count(E::DISCONNECTED) == 1 && r.adapter.count(E::NOT_CONNECTED) == 1,
              "gap: counted");
        // A second disconnect while closed is still a gap.
        (void)r.adapter.translate_frame(disconnected());
        expect(r.adapter.translate_frame(disconnected()), O::GAP, E::DISCONNECTED,
               "gap: disconnect while closed");
    }
    // Venue Disconnect packet.
    {
        Rig r{M::QUOTE};
        (void)r.adapter.translate_frame(frame(quote(seg_a, sec_a, bits(10.0f), 1)));
        expect(r.adapter.translate_frame(frame(venue_disconnect(805))), O::GAP, E::VENUE_DISCONNECT,
               "gap: venue disconnect packet");
        check(!r.adapter.connected() && !r.snap(inst_a).value().validity().price_valid,
              "gap: venue disconnect closes the stream");
        Packet bad = venue_disconnect(805);
        bad.bytes().push_back(0);
        expect(r.adapter.translate_frame(connected()), O::NO_EVENT, std::nullopt, "gap: reopen");
        expect(r.adapter.translate_frame(frame(bad)), O::DROPPED, E::LENGTH_MISMATCH,
               "gap: a malformed disconnect packet is only dropped");
        check(r.adapter.connected(), "gap: still connected after a malformed disconnect");
    }
    // Unannounced reconnect: a gap, and the new connection is open.
    {
        Rig r{M::TICKER};
        (void)r.adapter.translate_frame(frame(ticker(seg_a, sec_a, bits(10.0f))));
        expect(r.adapter.translate_frame(connected()), O::GAP, E::RECONNECTED,
               "gap: CONNECTED on an open stream");
        check(r.adapter.connected() && r.adapter.awaiting_fresh_data(d::InstrumentId{inst_a}),
              "gap: reconnect opens and awaits fresh data");
        check(r.adapter.translate_frame(frame(ticker(seg_a, sec_a, bits(11.0f)))).outcome ==
                      O::APPLIED &&
                  r.snap(inst_a).value().validity().all_valid(),
              "gap: fresh data after the reconnect");
    }
    // Heartbeat silence: at the timeout alive, one nanosecond past it a gap.
    {
        Rig r{M::TICKER};
        (void)r.adapter.translate_frame(frame(ticker(seg_a, sec_a, bits(10.0f))));
        r.at(heartbeat_ns);
        expect(r.adapter.check_liveness(), O::NO_EVENT, std::nullopt, "heartbeat: at the timeout");
        r.at(heartbeat_ns + 1);
        expect(r.adapter.check_liveness(), O::GAP, E::HEARTBEAT_TIMEOUT,
               "heartbeat: one nanosecond past");
        check(!r.adapter.connected(), "heartbeat: closed");
    }
    {
        Rig r{M::TICKER};
        r.at(heartbeat_ns);
        expect(r.adapter.translate_frame(heartbeat()), O::NO_EVENT, std::nullopt,
               "heartbeat: keep-alive at the timeout");
        r.at(2 * heartbeat_ns);
        expect(r.adapter.translate_frame(frame(ticker(seg_a, sec_a, bits(10.0f)))), O::APPLIED,
               std::nullopt, "heartbeat: a keep-alive refreshed the deadline");
        r.at(3 * heartbeat_ns + 1);
        expect(r.adapter.translate_frame(frame(ticker(seg_a, sec_a, bits(10.0f)))), O::GAP,
               E::HEARTBEAT_TIMEOUT, "heartbeat: a late packet reveals the silence");
        check(r.adapter.events_applied() == 1, "heartbeat: the late packet is not applied");
        r.at(3 * heartbeat_ns + 2);
        expect(r.adapter.translate_frame(connected()), O::NO_EVENT, std::nullopt,
               "heartbeat: a new connection");
    }
    {
        Rig r{M::TICKER};
        r.at(heartbeat_ns + 1);
        expect(r.adapter.translate_frame(connected()), O::GAP, E::HEARTBEAT_TIMEOUT,
               "heartbeat: CONNECTED after a silence reports it");
        check(r.adapter.connected(), "heartbeat: and opens the new connection");
    }
    {
        Rig r{M::TICKER};
        (void)r.adapter.translate_frame(frame(ticker(seg_a, sec_a, bits(10.0f))));
        r.at(heartbeat_ns + 1);
        const auto s = r.snap(inst_a);
        check(!r.adapter.connected() && !s.value().validity().price_valid &&
                  r.adapter.count(E::HEARTBEAT_TIMEOUT) == 1,
              "heartbeat: a snapshot after the silence declares the gap");
    }
    // A frame kind outside the enum is a gap.
    {
        Rig r{M::TICKER};
        expect(r.adapter.translate_frame(ad::DhanFeedFrame{static_cast<F>(9), {}}), O::GAP,
               E::FRAME_KIND_INVALID, "gap: invalid frame kind");
        check(!r.adapter.connected(), "gap: invalid frame kind closes the stream");
    }
}

// ---------------------------------------------------------------------------
// Latches
// ---------------------------------------------------------------------------

void expect_latched(ad::DhanMarketDataAdapter& a, ME why, std::string_view what)
{
    check(a.failed() && a.failure() == why && !a.connected(),
          std::string{what} + ": latched " + std::string{md::to_string(why)});
    const auto r = a.translate_frame(heartbeat());
    check(r.outcome == O::ADAPTER_FAILED && r.error == why, std::string{what} + ": frames refused");
    check(a.check_liveness().outcome == O::ADAPTER_FAILED,
          std::string{what} + ": liveness refused");
    check(a.subscribe(d::InstrumentId{12'345}) == ME::ADAPTER_FAILED &&
              a.snapshot(d::InstrumentId{inst_a}).error() == ME::ADAPTER_FAILED,
          std::string{what} + ": port calls refused");
}

void test_latches()
{
    {
        Rig r{M::TICKER};
        r.at(100);
        (void)r.adapter.translate_frame(heartbeat());
        r.at(99);
        const auto rep = r.adapter.translate_frame(frame(ticker(seg_a, sec_a, bits(1.0f))));
        check(rep.outcome == O::ADAPTER_FAILED && rep.error == ME::CLOCK_REGRESSION,
              "latch: clock regression on a frame");
        r.at(1'000);
        expect_latched(r.adapter, ME::CLOCK_REGRESSION, "latch: clock regression");
    }
    {
        Rig r{M::TICKER};
        r.at(100);
        (void)r.adapter.check_liveness();
        r.at(50);
        check(r.snap(inst_a).error() == ME::CLOCK_REGRESSION,
              "latch: clock regression on snapshot");
        expect_latched(r.adapter, ME::CLOCK_REGRESSION, "latch: snapshot regression");
    }
    // Contract identity exhaustion: the last contract ID is used once.
    {
        auto c = make_config(M::FULL);
        c.first_contract_id = d::ContractId{std::numeric_limits<std::uint64_t>::max() - 1};
        Rig r{M::FULL, c};
        const auto rep = r.adapter.translate_frame(
            frame(full(seg_a, sec_a, bits(10.0f), 1, bits(9.0f), 1, bits(11.0f), 1)));
        check(rep.outcome == O::ADAPTER_FAILED && rep.error == ME::IDENTITY_EXHAUSTED &&
                  r.adapter.events_applied() == 2,
              "latch: identity exhausted on the third event");
        expect_latched(r.adapter, ME::IDENTITY_EXHAUSTED, "latch: identity");
    }
    // Feed sequence exhaustion for one instrument.
    {
        Rig r{M::TICKER};
        const auto h = d::ContractHeader::create(d::ContractId{9'000}, d::ProducerId{99},
                                                 d::SequenceNumber{1}, t_at(0));
        const auto ev = d::MarketEvent::create(
            h.value(), d::InstrumentId{inst_a}, T::TRADE, price_of(10), d::Quantity{1}, t_at(0),
            t_at(0), d::SequenceNumber{std::numeric_limits<std::uint64_t>::max()});
        check(!r.adapter.on_event(ev.value()).has_value(), "latch: last feed sequence applied");
        const auto rep = r.adapter.translate_frame(frame(ticker(seg_a, sec_a, bits(1.0f))));
        check(rep.outcome == O::ADAPTER_FAILED && rep.error == ME::IDENTITY_EXHAUSTED,
              "latch: no feed sequence after the last");
        expect_latched(r.adapter, ME::IDENTITY_EXHAUSTED, "latch: feed sequence");
    }
}

// ---------------------------------------------------------------------------
// Mock transport (tests only; ADR-0004 E2)
// ---------------------------------------------------------------------------

class MockDhanFeedTransport final : public ad::DhanFeedTransportPort {
  public:
    ad::DhanFeedOpenStatus open(const ad::DhanFeedSubscription& subscription) noexcept override
    {
        opened_.push_back(subscription);
        return refuse ? ad::DhanFeedOpenStatus::NOT_STARTED : ad::DhanFeedOpenStatus::STARTED;
    }

    std::optional<ad::DhanFeedFrame> poll() noexcept override
    {
        ++polls_;
        if (frames_.empty()) {
            return std::nullopt;
        }
        ad::DhanFeedFrame f = std::move(frames_.front());
        frames_.pop_front();
        return f;
    }

    void close() noexcept override { ++closes_; }

    void script(ad::DhanFeedFrame f) { frames_.push_back(std::move(f)); }
    std::size_t pending() const { return frames_.size(); }
    const std::vector<ad::DhanFeedSubscription>& opened() const { return opened_; }
    int closes() const { return closes_; }
    int polls() const { return polls_; }

    bool refuse = false;

  private:
    std::deque<ad::DhanFeedFrame> frames_;
    std::vector<ad::DhanFeedSubscription> opened_;
    int closes_ = 0;
    int polls_ = 0;
};

void test_mock_transport_flow()
{
    auto c = make_config(M::FULL);
    c.max_frames_per_pump = 4;
    d::ManualClock clock{t_at(0)};
    auto a = make_adapter(clock, M::FULL, c);
    md::MarketDataPort& port = a;
    check(!port.subscribe(d::InstrumentId{inst_a}).has_value() &&
              !port.subscribe(d::InstrumentId{inst_b}).has_value(),
          "flow: subscribed through the port");
    MockDhanFeedTransport transport;
    ad::DhanFeedTransportPort& feed = transport;
    const auto subscription = a.subscription();
    check(subscription.has_value() && feed.open(*subscription) == ad::DhanFeedOpenStatus::STARTED &&
              transport.opened().size() == 1 && transport.opened()[0] == *subscription,
          "flow: opened through the port with the subscription");

    transport.script(connected());
    transport.script(
        frame(full(seg_a, sec_a, bits(100.0f), 5, bits(99.95f), 10, bits(100.05f), 20)));
    transport.script(heartbeat());
    transport.script(frame(ticker(seg_a, sec_a, bits(1.0f))));  // Mode mismatch.
    transport.script(frame(full(seg_b, sec_b, bits(50.0f), 5, bits(49.95f), 10, bits(50.05f), 20)));
    transport.script(frame(full(seg_c, sec_c, bits(70.0f), 5, bits(69.95f), 10, bits(70.05f), 20)));
    transport.script(disconnected());

    clock.set_time(t_at(10));
    const auto first = a.pump(transport);
    check(first.has_value() && first.report() == ad::DhanPumpReport{4, 3, 0, 1, 0},
          "flow: the first pump reads the frame budget");
    check(transport.pending() == 3, "flow: three frames left");
    clock.set_time(t_at(20));
    const auto second = a.pump(transport);
    // B applied (3 events); C mapped but not subscribed (3 refused); a gap.
    check(second.has_value() && second.report() == ad::DhanPumpReport{3, 3, 3, 1, 1},
          "flow: the second pump drains the script");
    check(transport.pending() == 0, "flow: drained");
    const auto empty = a.pump(transport);
    check(empty.has_value() && empty.report() == ad::DhanPumpReport{0, 0, 0, 0, 0},
          "flow: nothing pending");

    const auto sa = port.snapshot(d::InstrumentId{inst_a});
    check(sa.has_value() && sa.value().last_valid_price() == std::optional{price_of(1'000'000)} &&
              !sa.value().validity().price_valid && sa.value().validity().not_crossed &&
              sa.value().age() == d::Duration{10},
          "flow: A priced, invalid after the disconnect");
    check(a.count(E::MODE_MISMATCH) == 1 && a.count(E::EVENT_REFUSED) == 1 &&
              a.count(E::DISCONNECTED) == 1,
          "flow: drops and the gap counted");

    // The caller closes and reopens; a refused open leaves the stream closed.
    feed.close();
    transport.refuse = true;
    check(feed.open(*subscription) == ad::DhanFeedOpenStatus::NOT_STARTED, "flow: a refused open");
    expect(a.check_liveness(), O::DROPPED, E::NOT_CONNECTED, "flow: still closed");
    check(transport.closes() == 1 && transport.opened().size() == 2,
          "flow: one close and two opens, all to the mock");

    // Clock regression stops a pump before it polls.
    const int polls = transport.polls();
    clock.set_time(t_at(5));
    const auto regressed = a.pump(transport);
    check(!regressed.has_value() && regressed.error() == ME::CLOCK_REGRESSION &&
              transport.polls() == polls,
          "flow: clock regression latches before polling");
    const auto after = a.pump(transport);
    check(!after.has_value() && after.error() == ME::ADAPTER_FAILED, "flow: latched");
}

// ---------------------------------------------------------------------------
// Digest
// ---------------------------------------------------------------------------

std::optional<d::Sha256Digest> run_session(std::int64_t step, float last)
{
    Rig r{M::TICKER};
    for (int i = 1; i <= 5; ++i) {
        r.at(i * step);
        (void)r.adapter.translate_frame(
            frame(ticker(seg_a, sec_a, bits(last + static_cast<float>(i)))));
        (void)r.snap(inst_a);
    }
    return r.adapter.digest();
}

void test_digest()
{
    const auto a = run_session(1'000, 10.0f);
    const auto b = run_session(1'000, 10.0f);
    check(a && b && *a == *b && !a->is_zero(), "digest: identical inputs, identical digests");
    const auto c = run_session(1'001, 10.0f);
    const auto e = run_session(1'000, 10.5f);
    check(c && e && *a != *c && *a != *e, "digest: different times or prices differ");

    // The layout: one Ticker event, encoded by hand as documented (tag,
    // version, header, instrument, type, price, size, exchange time in
    // nanoseconds, receive time, feed sequence, outcome), length-prefixed.
    Rig r{M::TICKER};
    r.at(25);
    (void)r.adapter.translate_frame(frame(ticker(seg_b, sec_b, bits(245.35f), base_seconds + 3)));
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
    u64(inst_b);
    record.push_back(0);
    i64(2'453'500);
    i64(0);
    i64((static_cast<std::int64_t>(base_seconds) + 3) * 1'000'000'000);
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
    check(record.size() == 84 && want && r.adapter.digest() == want,
          "digest: the documented event layout, trade time in nanoseconds");
}

// ---------------------------------------------------------------------------
// Sink (TPLAT-086)
// ---------------------------------------------------------------------------

class RecordingSink final : public md::MarketEventSink {
  public:
    void on_applied(const d::MarketEvent& event) noexcept override { applied.push_back(event); }
    void on_unchanged(d::InstrumentId instrument, d::Timestamp) noexcept override
    {
        unchanged.push_back(instrument.value());
    }
    void on_gap() noexcept override { ++gaps; }

    std::vector<d::MarketEvent> applied;
    std::vector<std::uint64_t> unchanged;
    int gaps = 0;
};

// The same frames, with or without a sink; returns the digest.
std::optional<d::Sha256Digest> sink_session(md::MarketEventSink* sink)
{
    auto c = make_config(M::FULL);
    c.sink = sink;
    d::ManualClock clock{t_at(0)};
    auto a = make_adapter(clock, M::FULL, c);
    (void)a.subscribe(d::InstrumentId{inst_a});
    (void)a.translate_frame(connected());
    for (int i = 1; i <= 4; ++i) {
        clock.set_time(t_at(i * 100));
        (void)a.translate_frame(
            frame(full(seg_a, sec_a, bits(100.0f + static_cast<float>(i)), 5, bits(99.0f), 10,
                       bits(101.0f + static_cast<float>(i)), 20)));
        (void)a.translate_frame(
            frame(full(seg_b, sec_b, bits(50.0f), 5, bits(49.0f), 10, bits(51.0f), 20)));
        (void)a.snapshot(d::InstrumentId{inst_a});
    }
    (void)a.translate_frame(disconnected());
    return a.digest();
}

void test_sink()
{
    check(make_config(M::FULL).sink == nullptr, "sink: none unless configured");
    RecordingSink sink;
    auto c = make_config(M::FULL);
    c.sink = &sink;
    d::ManualClock clock{t_at(0)};
    auto a = make_adapter(clock, M::FULL, c);
    check(!a.subscribe(d::InstrumentId{inst_a}).has_value(), "sink: subscribed");
    expect(a.translate_frame(connected()), O::NO_EVENT, std::nullopt, "sink: connected");
    check(sink.applied.empty() && sink.gaps == 0, "sink: nothing reported before a packet");

    clock.set_time(t_at(10));
    const auto r1 = a.translate_frame(
        frame(full(seg_a, sec_a, bits(100.0f), 5, bits(99.95f), 10, bits(100.05f), 20)));
    check(r1.events_applied == 3 && sink.applied.size() == 3, "sink: every applied event reported");
    if (sink.applied.size() == 3) {
        const T want[] = {T::TRADE, T::BEST_BID, T::BEST_ASK};
        for (std::size_t i = 0; i < 3; ++i) {
            const d::MarketEvent& e = sink.applied[i];
            check(e.type() == want[i] && e.instrument() == d::InstrumentId{inst_a} &&
                      e.feed_sequence() == d::SequenceNumber{i + 1} &&
                      e.receive_time() == t_at(10) &&
                      e.header().producer() == d::ProducerId{producer},
                  "sink: reported event " + std::to_string(i) + " is the applied event");
        }
        check(sink.applied[0].price() == price_of(1'000'000) &&
                  sink.applied[1].size() == d::Quantity{10},
              "sink: reported values");
    }
    // Events the port refused (B is mapped, not subscribed) are not reported.
    expect(a.translate_frame(
               frame(full(seg_b, sec_b, bits(50.0f), 5, bits(49.0f), 10, bits(51.0f), 20))),
           O::DROPPED, E::EVENT_REFUSED, "sink: refused events");
    // Direct events are not feed observations.
    const auto direct = d::MarketEvent::create(sink.applied.at(0).header(), d::InstrumentId{inst_a},
                                               T::TRADE, price_of(1'000'100), d::Quantity{1},
                                               t_at(10), t_at(10), d::SequenceNumber{50});
    check(!a.on_event(direct.value()).has_value() && sink.applied.size() == 3 &&
              sink.unchanged.empty(),
          "sink: refused and direct events are not reported; nothing is unchanged");

    // Gaps: a disconnect, a venue Disconnect packet, then a latch (once).
    expect(a.translate_frame(disconnected()), O::GAP, E::DISCONNECTED, "sink: disconnect");
    check(sink.gaps == 1, "sink: a gap reported");
    expect(a.translate_frame(connected()), O::NO_EVENT, std::nullopt, "sink: reconnected");
    expect(a.translate_frame(frame(venue_disconnect(1))), O::GAP, E::VENUE_DISCONNECT,
           "sink: venue disconnect");
    check(sink.gaps == 2, "sink: a venue disconnect reported");
    clock.set_time(t_at(5));
    expect(a.translate_frame(heartbeat()), O::ADAPTER_FAILED, std::nullopt, "sink: latched");
    (void)a.translate_frame(heartbeat());
    check(sink.gaps == 3 && sink.applied.size() == 3, "sink: the first latch reported once");

    // The sink observes only: the digest is the same with and without it.
    RecordingSink other;
    const auto with = sink_session(&other);
    const auto without = sink_session(nullptr);
    check(with && without && *with == *without && other.applied.size() == 12 && other.gaps == 1,
          "sink: identical digests with and without a sink");
}

// ---------------------------------------------------------------------------
// Citations (ADR-0004 E1)
// ---------------------------------------------------------------------------

void test_citations()
{
    std::map<std::string_view, std::uint32_t> cited;
    for (const ad::DhanWireCitation& c : ad::dhan_wire_citations) {
        check(!c.name.empty() && cited.emplace(c.name, c.value).second,
              "citation: distinct name " + std::string{c.name});
        check(c.label == "UNCONFIRMED", "citation: " + std::string{c.name} + " is UNCONFIRMED");
        check(c.open_questions[0] == "Q04" && c.open_questions[1] == "Q17" &&
                  c.questionnaire_items[0] == "DHN-29",
              "citation: " + std::string{c.name} + " cites Q04, Q17, and DHN-29");
    }
    check(cited.size() == ad::dhan_wire_citation_count, "citation: count");

    // Each constant the decoder uses is cited with its value.
    const std::pair<std::string_view, std::size_t> used[] = {
        {"little_endian", w::little_endian},
        {"price_binary32_bytes", w::price_binary32_bytes},
        {"trade_time_epoch_seconds", w::trade_time_epoch_seconds},
        {"header_size", w::header_size},
        {"header_code_offset", w::header_code_offset},
        {"header_length_offset", w::header_length_offset},
        {"header_segment_offset", w::header_segment_offset},
        {"header_security_offset", w::header_security_offset},
        {"code_ticker", w::code_ticker},
        {"code_quote", w::code_quote},
        {"code_full", w::code_full},
        {"code_disconnect", w::code_disconnect},
        {"ticker_size", w::ticker_size},
        {"quote_size", w::quote_size},
        {"full_size", w::full_size},
        {"disconnect_size", w::disconnect_size},
        {"last_price_offset", w::last_price_offset},
        {"ticker_trade_time_offset", w::ticker_trade_time_offset},
        {"last_quantity_offset", w::last_quantity_offset},
        {"trade_time_offset", w::trade_time_offset},
        {"depth_offset", w::depth_offset},
        {"depth_level_size", w::depth_level_size},
        {"depth_levels", w::depth_levels},
        {"depth_bid_quantity_offset", w::depth_bid_quantity_offset},
        {"depth_ask_quantity_offset", w::depth_ask_quantity_offset},
        {"depth_bid_price_offset", w::depth_bid_price_offset},
        {"depth_ask_price_offset", w::depth_ask_price_offset},
        {"disconnect_reason_offset", w::disconnect_reason_offset},
        {"full_depth_end", w::full_size},
        {"ticker_trade_time_end", w::ticker_size},
    };
    check(std::size(used) == ad::dhan_wire_citation_count, "citation: every constant listed");
    for (const auto& [name, value] : used) {
        const auto found = cited.find(name);
        check(found != cited.end() && found->second == value,
              "citation: " + std::string{name} + " = " + std::to_string(value));
    }
}

// ---------------------------------------------------------------------------
// Source scans (ADR-0004 E1, E3, E4): no network, host names, endpoint
// paths, ambient time, I/O, threads, randomness, or assert; only the allowed
// includes; no string literal in the adapter source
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
    // (A runtime assert( is found separately: static_assert is compile time.)
    "<cassert>", "reinterpret_cast", "memcpy", "<cstring>",
    // No execution path, no other adapter (market data only; no cross-broker
    // or cross-adapter link).
    "ExecutionRequest", "ExecutionIssuanceKey", "::issue(", "trading_platform::rms",
    "trading_platform/rms/", "trading_platform/execution/", "trading_platform/orchestration/",
    "trading_platform/kill_switch/", "trading_platform/reconciliation/", "trading_platform/replay/",
    "trading_platform/observability/", "trading_platform/shadow/", "trading_platform/sandbox/",
    "xts_rest_translator", "http_transport_port", "xts_socketio_translator",
    "socketio_transport_port", "recorded_market_data", "OperatorConsole", "submit"};

std::string lower(std::string_view text)
{
    std::string out{text};
    for (char& c : out) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

// The string literals of a source text (escape sequences kept as written).
std::vector<std::string> string_literals(const std::string& text)
{
    std::vector<std::string> out;
    bool in_line_comment = false;
    bool in_block_comment = false;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        const char next = i + 1 < text.size() ? text[i + 1] : '\0';
        if (in_line_comment) {
            in_line_comment = c != '\n';
            continue;
        }
        if (in_block_comment) {
            if (c == '*' && next == '/') {
                in_block_comment = false;
                ++i;
            }
            continue;
        }
        if (c == '/' && next == '/') {
            in_line_comment = true;
            continue;
        }
        if (c == '/' && next == '*') {
            in_block_comment = true;
            continue;
        }
        if (c == '\'') {
            i += (next == '\\') ? 3 : 2;  // A character literal.
            continue;
        }
        if (c != '"') {
            continue;
        }
        std::string literal;
        for (++i; i < text.size() && text[i] != '"'; ++i) {
            if (text[i] == '\\' && i + 1 < text.size()) {
                literal.push_back(text[i++]);
            }
            literal.push_back(text[i]);
        }
        out.push_back(literal);
    }
    return out;
}

bool upper_name(std::string_view s)
{
    if (s.empty()) {
        return false;
    }
    for (const char c : s) {
        if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_')) {
            return false;
        }
    }
    return true;
}

bool citation_id(std::string_view s)
{
    const auto digits2 = [](std::string_view t) {
        return t.size() == 2 && std::isdigit(static_cast<unsigned char>(t[0])) != 0 &&
               std::isdigit(static_cast<unsigned char>(t[1])) != 0;
    };
    return s.empty() || (s.size() == 3 && s[0] == 'Q' && digits2(s.substr(1))) ||
           (s.size() == 6 && s.starts_with("DHN-") && digits2(s.substr(4)));
}

// A literal that could be a URL, host name, or endpoint path.
bool location_like(std::string_view literal)
{
    if (literal.find("://") != std::string_view::npos || literal.starts_with("/") ||
        literal.starts_with("\\")) {
        return true;
    }
    for (std::size_t i = 1; i + 1 < literal.size(); ++i) {
        if (literal[i] == '.' && std::isalnum(static_cast<unsigned char>(literal[i - 1])) != 0 &&
            std::isalpha(static_cast<unsigned char>(literal[i + 1])) != 0) {
            return true;  // host.name
        }
    }
    return false;
}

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
    const std::string folded = lower(text);
    for (const std::string_view word :
         {"http://", "https://", "wss://", "ws://", ".com", ".net", ".in/", ".io/", "/v2/"}) {
        if (folded.find(word) != std::string::npos) {
            found.emplace_back(word);
        }
    }
    for (const std::string& literal : string_literals(text)) {
        if (location_like(literal)) {
            found.push_back("literal \"" + literal + "\"");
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
                line == "#include <trading_platform/adapters/dhan_feed_transport_port.hpp>" ||
                line == "#include <trading_platform/adapters/dhan_market_data_adapter.hpp>";
            check(allowed, "scan: allowed include in " + file.string() + ": " + line);
        } else if (line.rfind("#include \"", 0) == 0) {
            check(false, "scan: no quoted include in " + file.string() + ": " + line);
        }
    }
}

void test_source_scan(const std::filesystem::path& root)
{
    const auto inc = root / "include" / "trading_platform" / "adapters";
    const auto port_header = inc / "dhan_feed_transport_port.hpp";
    const auto adapter_header = inc / "dhan_market_data_adapter.hpp";
    const auto source = root / "src" / "adapter_dhan_market_data" / "dhan_market_data_adapter.cpp";
    const auto cmake = root / "src" / "adapter_dhan_market_data" / "CMakeLists.txt";

    for (const auto& file : {port_header, adapter_header, source, cmake}) {
        const std::string text = read_text(file);
        for (const std::string& finding : findings_in(text)) {
            check(false, "scan: '" + finding + "' in " + file.string());
        }
        check_includes(file, text);
    }

    // The adapter source has no string literal: every wire value comes from a
    // cited constant in the header.
    check(string_literals(read_text(source)).empty(), "scan: no string literal in the source");

    // Header literals: citation names, citation identifiers, the label, and
    // enum names only.
    std::set<std::string_view> cited;
    for (const ad::DhanWireCitation& c : ad::dhan_wire_citations) {
        cited.insert(c.name);
    }
    for (const std::string& literal : string_literals(read_text(adapter_header))) {
        const bool allowed = cited.contains(literal) || citation_id(literal) || upper_name(literal);
        check(allowed, "scan: header literal is cited or a name: \"" + literal + "\"");
    }
    for (const std::string& literal : string_literals(read_text(port_header))) {
        check(upper_name(literal), "scan: port header literal is an enum name: " + literal);
    }

    // The target links domain_contracts, market_data_api, and audit_api only:
    // no network library, no execution component, and no other adapter.
    const std::string cm = lower(read_text(cmake));
    for (const std::string_view lib :
         {"ws2_32", "wsock32", "winhttp", "wininet", "curl", "httpapi", "websocket", "ssl",
          "execution_api", "orchestration", "kill_switch", "rms", "xts_sandbox", "adapter_xts_rest",
          "adapter_xts_socketio", "adapter_recorded_market_data", "adapter_sim_matcher",
          "adapter_system_clock"}) {
        check(cm.find(std::string{"        "} + std::string{lib} + "\n") == std::string::npos,
              "scan: adapter_dhan_market_data does not link " + std::string{lib});
    }
    for (const std::string_view lib : {"domain_contracts", "market_data_api", "audit_api"}) {
        check(cm.find(std::string{"        "} + std::string{lib} + "\n") != std::string::npos,
              "scan: adapter_dhan_market_data links " + std::string{lib});
    }

    // Nothing in production includes the adapter or the transport port (only
    // tests use them until a composition root exists, ADR-0004 E2), except the
    // TPLAT-064 composition root (include/.../runner and src/platform_runner;
    // Gate 0 ruling C3), which its own test scans.
    std::size_t scanned = 0;
    for (const auto& dir : {root / "include", root / "src"}) {
        std::error_code ec;
        for (std::filesystem::recursive_directory_iterator it(dir, ec), end; !ec && it != end;
             it.increment(ec)) {
            const auto ext = it->path().extension();
            if (!it->is_regular_file() || (ext != ".hpp" && ext != ".cpp")) {
                continue;
            }
            const auto parent = it->path().parent_path().filename();
            if (parent == "runner" || parent == "platform_runner") {
                continue;
            }
            std::error_code eq;
            if (std::filesystem::equivalent(it->path(), port_header, eq) ||
                std::filesystem::equivalent(it->path(), adapter_header, eq) ||
                std::filesystem::equivalent(it->path(), source, eq)) {
                continue;
            }
            ++scanned;
            const std::string text = read_text(it->path());
            check(text.find("adapters/dhan_market_data_adapter.hpp") == std::string::npos &&
                      text.find("adapters/dhan_feed_transport_port.hpp") == std::string::npos,
                  "scan: no adapter or transport include in " + it->path().string());
        }
        check(!ec, "scan: production tree scanned: " + dir.string());
    }
    check(scanned > 30u, "scan: production sources scanned (" + std::to_string(scanned) + ")");

    // This test names no host: every "://" in it is a scan token or control.
    const std::string self = read_text(root / "tests" / "test_dhan_market_data.cpp");
    for (std::size_t pos = self.find("://"); pos != std::string::npos;
         pos = self.find("://", pos + 3)) {
        std::size_t end = pos + 3;
        while (end < self.size() && self[end] != '"' && self[end] != '/' && self[end] != ' ') {
            ++end;
        }
        const std::string host = self.substr(pos + 3, end - pos - 3);
        if (host.empty() || host == "\")" || host.front() == '"' || host == "\"," ||
            host.front() == ',') {
            continue;  // The scan tokens themselves.
        }
        check(host.ends_with(".test") || host.ends_with(".invalid") || host.ends_with(".example"),
              "scan: test host is reserved: " + host);
    }

    // Positive and negative controls.
    check(!findings_in("auto u = \"wss" + std::string{"://"} + "feed.example.com/stream\";\n")
               .empty(),
          "scan: detects a URL (positive control)");
    check(!findings_in("const char* h = \"feed.venue-synthetic.test\";\n").empty(),
          "scan: detects a host name literal (positive control)");
    check(!findings_in("const char* p = \"/marketfeed\";\n").empty(),
          "scan: detects a path literal (positive control)");
    check(!findings_in("#include <winsock2.h>\n").empty(),
          "scan: detects a network header (positive control)");
    check(!findings_in("#include <chrono>\n").empty(),
          "scan: detects ambient time (positive control)");
    check(!findings_in("assert(ok);\n").empty() && !findings_in("x; assert(ok);\n").empty(),
          "scan: detects a runtime assert (positive control)");
    check(findings_in("static_assert(sizeof(int) == 4);\n").empty(),
          "scan: allows static_assert (negative control)");
    check(!findings_in("std::memcpy(&f, p, 4);\n").empty(),
          "scan: detects unchecked byte copies (positive control)");
    check(!findings_in("#include <trading_platform/adapters/recorded_market_data.hpp>\n").empty(),
          "scan: detects the recorded source (positive control)");
    check(
        !findings_in("#include <trading_platform/adapters/xts_socketio_translator.hpp>\n").empty(),
        "scan: detects an XTS adapter (positive control)");
    check(
        !findings_in(read_text(root / "src" / "adapter_file_journal" / "file_journal.cpp")).empty(),
        "scan: detects file I/O (positive control)");
    check(findings_in("// see \"a/b.c\"\nconst char* x = \"application/octet-stream\";\n").empty(),
          "scan: ignores comments and media types (negative control)");
    check(string_literals("a(\"x\\\"y\", 'q', \"z\");") == std::vector<std::string>{"x\\\"y", "z"},
          "scan: string literal extraction (control)");
}

}  // namespace

int main(int argc, char** argv)
{
    if (argc != 2) {
        std::fprintf(stderr, "usage: dhan_market_data_test <repository root>\n");
        return 2;
    }
    const std::filesystem::path root{argv[1]};

    test_config();
    test_decode_layout();
    test_decode_lengths();
    test_prices();
    test_translation();
    test_port_rules();
    test_feed_sequence_and_times();
    test_dropped_packets();
    test_gaps();
    test_latches();
    test_mock_transport_flow();
    test_digest();
    test_sink();
    test_citations();
    test_source_scan(root);

#ifdef NDEBUG
    const bool ndebug_defined = true;
#else
    const bool ndebug_defined = false;
#endif
    std::printf("dhan_market_data_test: %d checks, %d failures (NDEBUG %s)\n", g_checks, g_failures,
                ndebug_defined ? "defined" : "not defined");
    return g_failures == 0 ? 0 : 1;
}
