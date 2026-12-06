#pragma once

// Offline DhanHQ v2 market-data feed adapter (TPLAT-063; ADR-0003 Addendum 1:
// DhanHQ v2 is market data only; ADR-0004 E1-E4 as extended by ADR-0004
// Addendum 1; broker-adapter spec sections 2 and 3.2; component-boundaries.md
// section 2, market-data).
//
// DhanMarketDataAdapter implements the market-data port over binary feed
// packets read from a DhanFeedTransportPort that its caller owns. It decodes
// each packet into domain::MarketEvent observations and keeps the latest state
// per instrument, under the same sequence and staleness rules as the recorded
// source (TPLAT-032). It opens no connection, performs no I/O, reads time only
// from an injected domain::Clock, uses runtime checks only (no assert), and
// writes no text. It is an adapter (adapter_dhan_market_data): only tests may
// depend on it until a composition root exists (ADR-0004 E2;
// scripts/check_dependency_direction.py).
//
// Everything venue-specific is a hypothesis ([H]). Each packet code, size,
// offset, and encoding below is UNCONFIRMED and cites its open questions
// (docs/compliance/open-questions.md) and questionnaire item
// (docs/compliance/broker-outreach/dhanhq-v2-questionnaire.md) in
// dhan_wire_citations. A confirmed answer changes a cited item; it never
// silently changes behaviour (ADR-0004 E1). The instrument table, the event
// identity, the staleness limit, the heartbeat timeout, and the frame budget
// are injected through DhanMarketDataConfig at run time; none is written here
// (ADR-0004 E3).
//
// Decoding (decode_packet), each failing closed:
//   - Every integer is little-endian. A packet is an 8-byte header (feed
//     response code u8, message length i16, exchange segment u8, security
//     identifier i32) and a payload. The message length must equal the packet
//     size, and the size must equal the size of the packet's kind exactly:
//     a short packet, trailing bytes, or a wrong length field is refused.
//   - Ticker: last traded price (binary32) and last trade time (i32 epoch
//     seconds). Quote: last traded price, quantity (i16), and time; session
//     statistics are not read. Full: the quote fields and five depth levels,
//     of which level one (best bid and ask price and quantity) is read.
//     Disconnect: a reason code (i16).
//   - Any other response code is CODE_UNKNOWN; nothing is guessed.
//   - A price is converted exactly from binary32 and rounded half away from
//     zero to domain::Price (0.0001 units). A NaN, an infinity, a value at or
//     below zero, or a value outside domain::Price is invalid: the event still
//     goes to the state with price zero, so its slot is flagged invalid
//     (RMS_MARKET_INVALID), and the previous price is kept.
//
// Translation (TPLAT-063 rulings a-f):
//   - Ticker emits TRADE (size 0: the packet has no quantity). Quote emits
//     TRADE with its quantity. Full emits TRADE, BEST_BID, and BEST_ASK from
//     depth level one. There is no combined BBO event.
//   - The venue packet carries no sequence number, so the adapter gives each
//     event the next feed sequence of its instrument (1 for the first). The
//     exchange time is the last trade time; the receive time is the clock
//     reading. (exchange segment, security identifier) maps to an instrument
//     only through the injected table; an unmapped key is SECURITY_UNMAPPED.
//   - A packet whose kind does not match the configured mode is
//     MODE_MISMATCH.
//   - A trade, bid, or ask slot takes an event's price when the price is
//     positive and the size is not negative (a Ticker trade has size 0);
//     otherwise the slot is flagged invalid and keeps its previous price.
//
// Connection and gaps (fail closed):
//   - Packets are applied only between a CONNECTED frame and the next gap. A
//     packet or keep-alive outside a connection is NOT_CONNECTED and dropped.
//   - A DISCONNECTED frame, a venue Disconnect packet, a silence (no frame of
//     any kind) longer than the heartbeat timeout, and a CONNECTED frame on an
//     open connection are gaps. A gap marks every instrument out of sequence
//     and its price invalid until a fresh packet for it is applied after a
//     new connection. A CONNECTED frame on an open connection starts the new
//     connection at once; every other gap closes the stream until the next
//     CONNECTED frame. The frame that reveals a silence is not applied (a
//     CONNECTED frame still opens the new connection). pump() takes one clock
//     reading for all the frames it reads, so the caller pumps more often
//     than the heartbeat timeout.
//   - A packet that cannot be decoded, has an unknown code, does not match
//     the mode, or names an unmapped instrument is dropped and counted; it
//     does not latch. A clock reading earlier than one already seen, identity
//     exhaustion, or allocation failure latches: every later call returns
//     ADAPTER_FAILED.
//
// snapshot() judges the state at the clock reading `now` as the recorded
// source does (age, staleness, crossed book), and price_valid is also false
// while the stream is not connected or the instrument awaits fresh data after
// a gap. digest() is SHA-256 over every dispatched event and every produced
// snapshot, in call order, encoded as documented at the recorded source's
// encode_market_event() and encode_market_state() (the same layout, written
// again here so neither adapter links the other) and preceded by its length
// (u32, little-endian).
//
// Sink (TPLAT-086): when the configuration names a market_data::MarketEventSink,
// every event applied from a packet is reported to it after it was applied,
// and every gap (and the first latching error) is reported as on_gap(). Every
// packet emits its events, so on_unchanged() is never called. Without a sink
// nothing changes, the digest included.
//
// Not thread-safe.

#include <trading_platform/adapters/dhan_feed_transport_port.hpp>
#include <trading_platform/audit/sha256.hpp>
#include <trading_platform/domain/clock.hpp>
#include <trading_platform/domain/contracts.hpp>
#include <trading_platform/domain/primitives.hpp>
#include <trading_platform/market_data/market_data_port.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace trading_platform::adapters {

// ---------------------------------------------------------------------------
// Errors
// ---------------------------------------------------------------------------

// Why a configuration was refused, a frame was dropped, or a gap was declared.
// Numeric values may be reported; never change or reuse them.
enum class DhanFeedError : std::uint8_t {
    CONFIG_INSTRUMENTS_INVALID = 0,  // Empty, too many, invalid, or duplicate entries.
    CONFIG_IDENTITY_INVALID = 1,     // A producer, contract ID, or first sequence is zero.
    CONFIG_STALENESS_INVALID = 2,    // The staleness limit is negative.
    CONFIG_HEARTBEAT_INVALID = 3,    // The heartbeat timeout is not positive.
    CONFIG_MODE_INVALID = 4,         // A mode outside DhanFeedMode.
    CONFIG_FRAME_LIMIT_INVALID = 5,  // Zero or above max_dhan_frames_per_pump.
    NOT_CONNECTED = 6,               // A packet or keep-alive outside a connection.
    DISCONNECTED = 7,                // The transport reported the connection lost (gap).
    VENUE_DISCONNECT = 8,            // The venue sent a Disconnect packet (gap).
    HEARTBEAT_TIMEOUT = 9,           // Silence longer than the heartbeat timeout (gap).
    RECONNECTED = 10,                // A new connection without a reported loss (gap).
    FRAME_KIND_INVALID = 11,         // A frame kind outside DhanFeedFrameKind (gap).
    PACKET_TOO_SHORT = 12,           // Fewer bytes than a packet header.
    LENGTH_MISMATCH = 13,            // Length field, packet size, and kind size disagree.
    CODE_UNKNOWN = 14,               // A feed response code with no hypothesis.
    MODE_MISMATCH = 15,              // A packet kind other than the configured mode's.
    SECURITY_UNMAPPED = 16,          // No instrument for the segment and security ID.
    EVENT_REFUSED = 17,              // The state refused every event of the packet.
    ADAPTER_FAILED = 18,             // An earlier error latched; every call fails.
};

inline constexpr std::uint8_t dhan_feed_error_count = 19;

constexpr std::string_view to_string(DhanFeedError v) noexcept
{
    switch (v) {
    case DhanFeedError::CONFIG_INSTRUMENTS_INVALID:
        return "CONFIG_INSTRUMENTS_INVALID";
    case DhanFeedError::CONFIG_IDENTITY_INVALID:
        return "CONFIG_IDENTITY_INVALID";
    case DhanFeedError::CONFIG_STALENESS_INVALID:
        return "CONFIG_STALENESS_INVALID";
    case DhanFeedError::CONFIG_HEARTBEAT_INVALID:
        return "CONFIG_HEARTBEAT_INVALID";
    case DhanFeedError::CONFIG_MODE_INVALID:
        return "CONFIG_MODE_INVALID";
    case DhanFeedError::CONFIG_FRAME_LIMIT_INVALID:
        return "CONFIG_FRAME_LIMIT_INVALID";
    case DhanFeedError::NOT_CONNECTED:
        return "NOT_CONNECTED";
    case DhanFeedError::DISCONNECTED:
        return "DISCONNECTED";
    case DhanFeedError::VENUE_DISCONNECT:
        return "VENUE_DISCONNECT";
    case DhanFeedError::HEARTBEAT_TIMEOUT:
        return "HEARTBEAT_TIMEOUT";
    case DhanFeedError::RECONNECTED:
        return "RECONNECTED";
    case DhanFeedError::FRAME_KIND_INVALID:
        return "FRAME_KIND_INVALID";
    case DhanFeedError::PACKET_TOO_SHORT:
        return "PACKET_TOO_SHORT";
    case DhanFeedError::LENGTH_MISMATCH:
        return "LENGTH_MISMATCH";
    case DhanFeedError::CODE_UNKNOWN:
        return "CODE_UNKNOWN";
    case DhanFeedError::MODE_MISMATCH:
        return "MODE_MISMATCH";
    case DhanFeedError::SECURITY_UNMAPPED:
        return "SECURITY_UNMAPPED";
    case DhanFeedError::EVENT_REFUSED:
        return "EVENT_REFUSED";
    case DhanFeedError::ADAPTER_FAILED:
        return "ADAPTER_FAILED";
    }
    return "INVALID";
}

// A value, or why there is none. Reading the value of a failure (or the error
// of a value) is a programming error and aborts in every build mode.
template <typename T> class DhanResult {
  public:
    DhanResult(T value) : state_{std::move(value)} {}
    DhanResult(DhanFeedError error) : state_{error} {}

    bool has_value() const noexcept { return std::holds_alternative<T>(state_); }

    const T& value() const
    {
        const T* v = std::get_if<T>(&state_);
        if (v == nullptr) {
            std::abort();
        }
        return *v;
    }

    T& value()
    {
        T* v = std::get_if<T>(&state_);
        if (v == nullptr) {
            std::abort();
        }
        return *v;
    }

    DhanFeedError error() const
    {
        const DhanFeedError* e = std::get_if<DhanFeedError>(&state_);
        if (e == nullptr) {
            std::abort();
        }
        return *e;
    }

  private:
    std::variant<T, DhanFeedError> state_;
};

// ---------------------------------------------------------------------------
// Wire hypotheses (every one UNCONFIRMED)
// ---------------------------------------------------------------------------

inline constexpr std::string_view dhan_unconfirmed_label = "UNCONFIRMED";

namespace dhan_feed_wire {

// Byte order and encodings (Q04, Q17; DHN-29).
inline constexpr std::uint32_t little_endian = 1;
inline constexpr std::size_t price_binary32_bytes = 4;
inline constexpr std::uint32_t trade_time_epoch_seconds = 1;
// Packet header (Q04, Q17; DHN-29).
inline constexpr std::size_t header_size = 8;
inline constexpr std::size_t header_code_offset = 0;
inline constexpr std::size_t header_length_offset = 1;
inline constexpr std::size_t header_segment_offset = 3;
inline constexpr std::size_t header_security_offset = 4;
// Feed response codes (Q04, Q17; DHN-29).
inline constexpr std::uint8_t code_ticker = 2;
inline constexpr std::uint8_t code_quote = 4;
inline constexpr std::uint8_t code_full = 8;
inline constexpr std::uint8_t code_disconnect = 50;
// Packet sizes, header included (Q04, Q17; DHN-29).
inline constexpr std::size_t ticker_size = 16;
inline constexpr std::size_t quote_size = 50;
inline constexpr std::size_t full_size = 162;
inline constexpr std::size_t disconnect_size = 10;
// Payload offsets from the start of the packet (Q04, Q17; DHN-29).
inline constexpr std::size_t last_price_offset = 8;
inline constexpr std::size_t ticker_trade_time_offset = 12;
inline constexpr std::size_t last_quantity_offset = 12;
inline constexpr std::size_t trade_time_offset = 14;
inline constexpr std::size_t depth_offset = 62;
inline constexpr std::size_t depth_level_size = 20;
inline constexpr std::size_t depth_levels = 5;
inline constexpr std::size_t depth_bid_quantity_offset = 0;
inline constexpr std::size_t depth_ask_quantity_offset = 4;
inline constexpr std::size_t depth_bid_price_offset = 12;
inline constexpr std::size_t depth_ask_price_offset = 16;
inline constexpr std::size_t disconnect_reason_offset = 8;

}  // namespace dhan_feed_wire

// One wire hypothesis: its name, its value, its label, the open questions it
// stands for, and the questionnaire items that ask the venue about it. An
// empty second entry is unused.
struct DhanWireCitation {
    std::string_view name;
    std::uint32_t value;
    std::string_view label;
    std::array<std::string_view, 2> open_questions;
    std::array<std::string_view, 2> questionnaire_items;
};

inline constexpr std::size_t dhan_wire_citation_count = 30;

namespace detail_dhan {
constexpr DhanWireCitation cite(std::string_view name, std::size_t value) noexcept
{
    return DhanWireCitation{name,
                            static_cast<std::uint32_t>(value),
                            dhan_unconfirmed_label,
                            {"Q04", "Q17"},
                            {"DHN-29", ""}};
}
}  // namespace detail_dhan

inline constexpr std::array<DhanWireCitation, dhan_wire_citation_count> dhan_wire_citations{{
    detail_dhan::cite("little_endian", dhan_feed_wire::little_endian),
    detail_dhan::cite("price_binary32_bytes", dhan_feed_wire::price_binary32_bytes),
    detail_dhan::cite("trade_time_epoch_seconds", dhan_feed_wire::trade_time_epoch_seconds),
    detail_dhan::cite("header_size", dhan_feed_wire::header_size),
    detail_dhan::cite("header_code_offset", dhan_feed_wire::header_code_offset),
    detail_dhan::cite("header_length_offset", dhan_feed_wire::header_length_offset),
    detail_dhan::cite("header_segment_offset", dhan_feed_wire::header_segment_offset),
    detail_dhan::cite("header_security_offset", dhan_feed_wire::header_security_offset),
    detail_dhan::cite("code_ticker", dhan_feed_wire::code_ticker),
    detail_dhan::cite("code_quote", dhan_feed_wire::code_quote),
    detail_dhan::cite("code_full", dhan_feed_wire::code_full),
    detail_dhan::cite("code_disconnect", dhan_feed_wire::code_disconnect),
    detail_dhan::cite("ticker_size", dhan_feed_wire::ticker_size),
    detail_dhan::cite("quote_size", dhan_feed_wire::quote_size),
    detail_dhan::cite("full_size", dhan_feed_wire::full_size),
    detail_dhan::cite("disconnect_size", dhan_feed_wire::disconnect_size),
    detail_dhan::cite("last_price_offset", dhan_feed_wire::last_price_offset),
    detail_dhan::cite("ticker_trade_time_offset", dhan_feed_wire::ticker_trade_time_offset),
    detail_dhan::cite("last_quantity_offset", dhan_feed_wire::last_quantity_offset),
    detail_dhan::cite("trade_time_offset", dhan_feed_wire::trade_time_offset),
    detail_dhan::cite("depth_offset", dhan_feed_wire::depth_offset),
    detail_dhan::cite("depth_level_size", dhan_feed_wire::depth_level_size),
    detail_dhan::cite("depth_levels", dhan_feed_wire::depth_levels),
    detail_dhan::cite("depth_bid_quantity_offset", dhan_feed_wire::depth_bid_quantity_offset),
    detail_dhan::cite("depth_ask_quantity_offset", dhan_feed_wire::depth_ask_quantity_offset),
    detail_dhan::cite("depth_bid_price_offset", dhan_feed_wire::depth_bid_price_offset),
    detail_dhan::cite("depth_ask_price_offset", dhan_feed_wire::depth_ask_price_offset),
    detail_dhan::cite("disconnect_reason_offset", dhan_feed_wire::disconnect_reason_offset),
    // The packet sizes follow from the offsets: a Full packet ends with its
    // depth levels, a Ticker packet with its trade time.
    detail_dhan::cite("full_depth_end",
                      dhan_feed_wire::depth_offset +
                          dhan_feed_wire::depth_level_size * dhan_feed_wire::depth_levels),
    detail_dhan::cite("ticker_trade_time_end", dhan_feed_wire::ticker_trade_time_offset + 4),
}};

static_assert(dhan_feed_wire::depth_offset +
                  dhan_feed_wire::depth_level_size * dhan_feed_wire::depth_levels ==
              dhan_feed_wire::full_size);
static_assert(dhan_feed_wire::ticker_trade_time_offset + 4 == dhan_feed_wire::ticker_size);
static_assert(dhan_feed_wire::header_size == dhan_feed_wire::last_price_offset);

// ---------------------------------------------------------------------------
// Decoded packets
// ---------------------------------------------------------------------------

// Kinds of packet that have a hypothesis. Numeric values may be reported;
// never change or reuse them.
enum class DhanPacketKind : std::uint8_t {
    TICKER = 0,
    QUOTE = 1,
    FULL = 2,
    DISCONNECT = 3,
};

inline constexpr std::uint8_t dhan_packet_kind_count = 4;

constexpr std::string_view to_string(DhanPacketKind v) noexcept
{
    switch (v) {
    case DhanPacketKind::TICKER:
        return "TICKER";
    case DhanPacketKind::QUOTE:
        return "QUOTE";
    case DhanPacketKind::FULL:
        return "FULL";
    case DhanPacketKind::DISCONNECT:
        return "DISCONNECT";
    }
    return "INVALID";
}

// A price as decoded: nullopt when it is NaN, infinite, not positive, or out
// of range (flagged invalid downstream).
using DhanPrice = std::optional<domain::Price>;

// One decoded packet. Fields a kind does not carry are zero or nullopt:
// last_quantity is 0 for TICKER; the depth fields are set for FULL only;
// disconnect_reason for DISCONNECT only (and nothing else is read from it).
struct DhanPacket {
    DhanPacketKind kind;
    std::uint8_t exchange_segment;
    std::int32_t security_id;
    DhanPrice last_price;
    domain::Quantity last_quantity;
    std::int32_t trade_time_seconds;
    DhanPrice best_bid;
    domain::Quantity best_bid_quantity;
    DhanPrice best_ask;
    domain::Quantity best_ask_quantity;
    std::int16_t disconnect_reason;

    friend bool operator==(const DhanPacket&, const DhanPacket&) = default;
};

// Decodes one packet (see the rules above). Pure: no state, no clock.
[[nodiscard]] DhanResult<DhanPacket> decode_packet(std::span<const std::uint8_t> bytes) noexcept;

// The domain price of a binary32 bit pattern, rounded half away from zero to
// 0.0001, or nullopt when it is NaN, infinite, not positive, or out of range.
[[nodiscard]] DhanPrice decode_price(std::uint32_t binary32_bits) noexcept;

// ---------------------------------------------------------------------------
// Injected configuration (ADR-0004 E3)
// ---------------------------------------------------------------------------

inline constexpr std::size_t max_dhan_instruments = 100'000;
inline constexpr std::size_t max_dhan_frames_per_pump = 1'000'000;

// One entry of the instrument table: a venue key and the platform instrument
// it stands for. The mapping is CONFIRM_WITH_BROKER_OR_API_DOCUMENTATION
// (domain::InstrumentId); it is filled at run time, and tests use synthetic
// keys only.
struct DhanInstrumentMapping {
    std::uint8_t exchange_segment;
    std::int32_t security_id;
    domain::InstrumentId instrument;

    friend bool operator==(const DhanInstrumentMapping&, const DhanInstrumentMapping&) = default;
};

// Every field is required; there are no defaults, because no value is
// confirmed.
struct DhanMarketDataConfig {
    // 1..max_dhan_instruments entries; every security ID positive, every
    // instrument valid; no venue key and no instrument listed twice.
    std::vector<DhanInstrumentMapping> instruments;
    // The subscription mode; packets of any other kind are MODE_MISMATCH.
    DhanFeedMode mode;
    // Identity of the contracts the adapter produces (events and snapshots).
    // Each later contract takes the next contract ID and sequence. After a
    // restart the caller injects values above every one already used for
    // this producer.
    domain::ProducerId producer;
    domain::ContractId first_contract_id;
    domain::SequenceNumber first_sequence;
    // Longest age before a snapshot is stale; not negative.
    domain::Duration max_staleness;
    // Longest silence (no frame of any kind) before the stream is treated as
    // lost (Q04; DHN-22). Must be positive.
    domain::Duration heartbeat_timeout;
    // Most frames one pump() reads, 1..max_dhan_frames_per_pump.
    std::size_t max_frames_per_pump;
    // Optional observer of applied feed events and gaps (TPLAT-086); it must
    // outlive the adapter. Null: none.
    market_data::MarketEventSink* sink = nullptr;
};

// ---------------------------------------------------------------------------
// Outcomes
// ---------------------------------------------------------------------------

// What one frame (or one liveness check) did. Numeric values may be reported;
// never change or reuse them.
enum class DhanFrameOutcome : std::uint8_t {
    APPLIED = 0,         // At least one event of a packet was applied.
    NO_EVENT = 1,        // Nothing to apply (connection opened or keep-alive).
    DROPPED = 2,         // The frame was refused; `fault` says why.
    GAP = 3,             // The stream lost continuity; `fault` says why.
    ADAPTER_FAILED = 4,  // The adapter is latched; `error` says why.
};

inline constexpr std::uint8_t dhan_frame_outcome_count = 5;

constexpr std::string_view to_string(DhanFrameOutcome v) noexcept
{
    switch (v) {
    case DhanFrameOutcome::APPLIED:
        return "APPLIED";
    case DhanFrameOutcome::NO_EVENT:
        return "NO_EVENT";
    case DhanFrameOutcome::DROPPED:
        return "DROPPED";
    case DhanFrameOutcome::GAP:
        return "GAP";
    case DhanFrameOutcome::ADAPTER_FAILED:
        return "ADAPTER_FAILED";
    }
    return "INVALID";
}

// The result of one frame. `fault` is present exactly when DROPPED or GAP.
// `error` is the first market-data refusal of an event of the packet (for
// example NOT_SUBSCRIBED), or the latching error when ADAPTER_FAILED.
struct DhanFrameReport {
    DhanFrameOutcome outcome;
    std::uint32_t events_applied;
    std::uint32_t events_dropped;
    std::optional<DhanFeedError> fault;
    std::optional<market_data::MarketDataError> error;

    friend bool operator==(const DhanFrameReport&, const DhanFrameReport&) = default;
};

// Totals of one pump() call.
struct DhanPumpReport {
    std::uint64_t frames;
    std::uint64_t events_applied;
    std::uint64_t events_dropped;
    std::uint64_t frames_dropped;
    std::uint64_t gaps;

    friend bool operator==(const DhanPumpReport&, const DhanPumpReport&) = default;
};

// The report of one pump() call, or the error that latched the adapter.
// Frames handled before a latching error stay handled. Reading the report of a
// failed result (or the error of a successful one) aborts in every build mode.
class DhanPumpResult {
  public:
    DhanPumpResult(DhanPumpReport report) : state_{report} {}
    DhanPumpResult(market_data::MarketDataError error) : state_{error} {}

    bool has_value() const noexcept { return std::holds_alternative<DhanPumpReport>(state_); }

    const DhanPumpReport& report() const
    {
        const auto* v = std::get_if<DhanPumpReport>(&state_);
        if (v == nullptr) {
            std::abort();
        }
        return *v;
    }

    market_data::MarketDataError error() const
    {
        const auto* e = std::get_if<market_data::MarketDataError>(&state_);
        if (e == nullptr) {
            std::abort();
        }
        return *e;
    }

  private:
    std::variant<DhanPumpReport, market_data::MarketDataError> state_;
};

// ---------------------------------------------------------------------------
// DhanMarketDataAdapter
// ---------------------------------------------------------------------------

class DhanMarketDataAdapter final : public market_data::MarketDataPort {
  public:
    // Validates the configuration. The clock must outlive the adapter; it is
    // only read.
    [[nodiscard]] static DhanResult<DhanMarketDataAdapter>
    create(DhanMarketDataConfig config, const domain::Clock& clock) noexcept;

    [[nodiscard]] std::optional<market_data::MarketDataError>
    subscribe(domain::InstrumentId instrument) noexcept override;

    // Applies one observation, as for the recorded source. It never ends the
    // wait for fresh data after a gap: only a packet does.
    [[nodiscard]] std::optional<market_data::MarketDataError>
    on_event(const domain::MarketEvent& event) noexcept override;

    [[nodiscard]] market_data::MarketStateResult
    snapshot(domain::InstrumentId instrument) noexcept override;

    // The subscription for the configured mode and every configured venue key,
    // in table order. Building it does not change the connection state; the
    // transport's CONNECTED frame does. May fail only on allocation.
    [[nodiscard]] std::optional<DhanFeedSubscription> subscription() const noexcept;

    // Handles one frame at one clock reading.
    [[nodiscard]] DhanFrameReport translate_frame(const DhanFeedFrame& frame) noexcept;

    // Reads one clock reading, then polls the transport and handles frames
    // until none is pending or max_frames_per_pump were read.
    [[nodiscard]] DhanPumpResult pump(DhanFeedTransportPort& transport) noexcept;

    // Checks the heartbeat deadline without a frame: NO_EVENT while the
    // stream is open and within the deadline, a GAP when the deadline passed,
    // and DROPPED (NOT_CONNECTED) while no connection is open. The caller
    // calls it while no frames arrive.
    [[nodiscard]] DhanFrameReport check_liveness() noexcept;

    // Digest of every dispatched event and produced snapshot so far.
    std::optional<domain::Sha256Digest> digest() const noexcept;

    bool connected() const noexcept { return connected_; }
    bool failed() const noexcept { return failure_.has_value(); }
    // The error that latched the adapter, if any.
    std::optional<market_data::MarketDataError> failure() const noexcept { return failure_; }
    std::uint64_t events_applied() const noexcept { return events_applied_; }
    std::uint64_t events_dropped() const noexcept { return events_dropped_; }
    std::uint64_t gaps() const noexcept { return gaps_; }
    // Frames dropped or gaps declared for one reason.
    std::uint64_t count(DhanFeedError reason) const noexcept
    {
        const auto i = static_cast<std::size_t>(reason);
        return i < fault_counts_.size() ? fault_counts_[i] : 0u;
    }
    // True when the instrument is subscribed and waits for fresh data after a
    // gap.
    bool awaiting_fresh_data(domain::InstrumentId instrument) const noexcept;

  private:
    struct PriceSlot {
        std::optional<domain::Price> price;
        bool invalid = false;
    };

    struct InstrumentState {
        PriceSlot trade;
        PriceSlot bid;
        PriceSlot ask;
        std::optional<domain::SequenceNumber> last_feed_sequence;
        std::optional<domain::Timestamp> last_receive_time;
        bool in_sequence = true;
        bool awaiting_fresh = false;
    };

    struct VenueKey {
        std::uint8_t exchange_segment;
        std::int32_t security_id;

        friend auto operator<=>(const VenueKey&, const VenueKey&) = default;
    };

    DhanMarketDataAdapter(DhanMarketDataConfig config, const domain::Clock& clock,
                          std::map<VenueKey, domain::InstrumentId> table);

    market_data::MarketDataError latch(market_data::MarketDataError error) noexcept;
    std::optional<market_data::MarketDataError> observe(domain::Timestamp now) noexcept;
    std::optional<domain::ContractHeader> next_header(domain::Timestamp produced_at) noexcept;
    std::optional<market_data::MarketDataError>
    dispatch(const domain::MarketEvent& event, domain::Timestamp now, bool from_feed) noexcept;
    std::optional<market_data::MarketDataError>
    apply(const domain::MarketEvent& event, domain::Timestamp now, bool from_feed) noexcept;
    DhanFrameReport handle(const DhanFeedFrame& frame, domain::Timestamp now) noexcept;
    DhanFrameReport handle_packet(std::span<const std::uint8_t> bytes,
                                  domain::Timestamp now) noexcept;
    // Declares a gap at `now`; `open` is whether a new connection is open.
    DhanFrameReport gap(DhanFeedError reason, bool open) noexcept;
    DhanFrameReport dropped(DhanFeedError reason) noexcept;
    DhanFrameReport failed_report() const noexcept;
    bool heartbeat_expired(domain::Timestamp now) const noexcept;

    DhanMarketDataConfig config_;
    const domain::Clock* clock_;
    std::map<VenueKey, domain::InstrumentId> table_;
    std::optional<std::uint64_t> next_contract_id_;
    std::optional<domain::SequenceNumber> next_sequence_;

    std::map<std::uint64_t, InstrumentState> instruments_;
    audit::Sha256 hasher_;
    std::uint64_t events_applied_ = 0;
    std::uint64_t events_dropped_ = 0;
    std::uint64_t gaps_ = 0;
    std::array<std::uint64_t, dhan_feed_error_count> fault_counts_{};
    std::optional<domain::Timestamp> latest_time_;
    std::optional<domain::Timestamp> last_alive_;
    bool connected_ = false;
    std::optional<market_data::MarketDataError> failure_;
};

}  // namespace trading_platform::adapters
