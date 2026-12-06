#pragma once

// Offline Symphony XTS Market Data API binary-feed adapter (TPLAT-085;
// ADR-0004 E1-A2 and E2-A2 in Addendum 2; Gate 0 rulings 1-5).
//
// XtsMarketDataAdapter implements the market-data port over the binary
// attachments of Socket.IO events read from a SocketIoTransportPort that its
// caller owns. It splits each attachment into packets, inflates compressed
// payloads (raw_inflate.hpp), decodes touchline (1501) and market depth (1502)
// messages into domain::MarketEvent observations, and keeps the latest state
// per instrument under the same sequence and staleness rules as the recorded
// source (TPLAT-032). It opens no connection, performs no I/O, reads time only
// from an injected domain::Clock, uses runtime checks only (no assert), and
// writes no text. It is an adapter (adapter_xts_market_data): only tests may
// depend on it until a composition root wires it (ADR-0004 E2;
// scripts/check_dependency_direction.py).
//
// Everything venue-specific is a hypothesis ([H]). Each message code, size,
// offset, and encoding below is UNCONFIRMED and cites its open questions
// (docs/compliance/open-questions.md) and questionnaire item
// (docs/compliance/broker-outreach/symphony-xts-v2-questionnaire.md) in
// xts_md_wire_citations. The evidence is the XTS API change log for releases
// 1.160 to 1.162 (2026-02-01, both price encodings) and a read-only capture of
// 2026-10-06 (the binary64 encoding). A confirmed answer changes a cited item;
// it never silently changes behaviour (ADR-0004 E1). The price encoding, the
// price divisors, the instrument table, the binary event names, the venue
// clock offset, the staleness limit, the heartbeat timeout, and the frame
// budget are injected through XtsMarketDataConfig at run time; none is written
// here (ADR-0004 E3; ADR-0005 H8).
//
// Packets (next_packet), each failing closed:
//   - An attachment holds one or more packets back to back. Each starts with
//     a compression flag (u8: 0 plain, 1 raw DEFLATE), the message code (u16),
//     exchange segment (i16), exchange instrument identifier (i32), book type
//     (i16), market type (i16), and uncompressed size (u16), then, only when
//     compressed, the compressed size (u16): a 15- or 17-byte header. Every
//     integer is little-endian. Another flag, or a size that runs past the
//     attachment, stops the attachment: no later packet in it can be framed.
//
// Messages (decode_packet), each failing closed:
//   - Codes other than 1501 and 1502 are CODE_IGNORED: counted, never
//     inflated or decoded (E1-A2).
//   - The payload is inflated (or taken as is) and must be exactly the
//     uncompressed size, which must be exactly the configured encoding's size
//     for the code (binary64: 1501 204 bytes, 1502 432; integer with divisor:
//     1501 160, 1502 348). The encoding is never inferred from a packet: the
//     message version is 4 in both encodings.
//   - The message header (code u16, version u16, application type u16, token
//     u64, sequence number u64, skip bytes i32, segment i16, instrument i32,
//     exchange time u64) must repeat the packet's code, segment, and
//     instrument; a version below 4 (no sequence number) is refused.
//   - A depth row is size (i64), price (binary64, or i32 divided by the
//     segment's divisor), order count (u32), and a flag (i16). 1501 carries
//     one bid and one ask row; 1502 a bid count (i32), the bid rows, an ask
//     count, the ask rows (each count must be 5), then a repeated touchline
//     bid and ask. Both continue with the last update time (u64), last traded
//     price, last traded quantity (i64), total buy and sell quantity (i64),
//     cumulative volume (i64), average price, and last trade time (i64);
//     session statistics are not read.
//   - A price that is NaN, infinite, not positive, or outside domain::Price
//     after rounding half away from zero to 0.0001 is invalid: its event goes
//     to the state with price zero, so its slot is flagged invalid
//     (RMS_MARKET_INVALID) and the previous price is kept.
//   - Times count seconds since 1980-01-01 on the venue's wall clock. A time
//     at or above 2^32 is TIME_INVALID. The injected offset of that clock from
//     UTC is subtracted (1-second resolution).
//
// Translation (Gate 0 rulings 2-4):
//   - Change-only emission. BEST_BID or BEST_ASK (depth level one; levels two
//     to five are decoded and validated but not emitted) is emitted when its
//     price or size differs from the last one applied for the instrument,
//     whichever code brought it (first arrival wins), unless its exchange time
//     is older than that one's (a late packet never reverts the book; counted
//     as stale_suppressed). TRADE is emitted only when (cumulative volume,
//     last trade time) advances past the last trade applied, so a trade is
//     never emitted twice. Within a packet the order is TRADE, BEST_BID,
//     BEST_ASK. A packet that changes nothing is unchanged, not dropped.
//   - The adapter gives each event the next feed sequence of its instrument
//     (1 for the first), as the DhanHQ adapter does: the venue sequence number
//     repeats and cannot serve. The venue number is kept per (code,
//     instrument): one below the last seen drops the packet
//     (XTS_SEQUENCE_REGRESSION) and marks the instrument out of sequence
//     until its next applied event.
//   - The exchange time of a TRADE is the last trade time; of a BEST_BID or
//     BEST_ASK, the message's exchange time. The receive time is the clock
//     reading. (exchange segment, instrument identifier) maps to an instrument
//     only through the injected table, limited to the derivatives segment in
//     this ticket; an unmapped key is INSTRUMENT_UNMAPPED.
//
// Connection and gaps: as the DhanHQ adapter (TPLAT-063). Events are applied
// only between a CONNECTED frame and the next gap. A DISCONNECTED frame, a
// silence longer than the heartbeat timeout, and a CONNECTED frame on an open
// connection are gaps: every instrument is out of sequence, its price invalid,
// and its emission memory and venue sequence numbers forgotten until a fresh
// packet for it is applied. An event whose name is not configured, or that
// carries no attachment, is dropped and counted. A clock reading earlier than
// one already seen, identity exhaustion, or allocation failure latches: every
// later call returns ADAPTER_FAILED.
//
// snapshot() and digest() are as for the DhanHQ adapter (the same canonical
// encodings, written again here so neither adapter links the other).
//
// Sink (TPLAT-086): when the configuration names a market_data::MarketEventSink,
// every event applied from a packet is reported to it after it was applied; a
// packet for a subscribed instrument that emitted nothing because nothing
// changed is reported as on_unchanged() (so a quiet instrument is not mistaken
// for a silent feed); every gap (and the first latching error) is reported as
// on_gap(). Without a sink nothing changes, the digest included.
//
// Not thread-safe.

#include <trading_platform/adapters/raw_inflate.hpp>
#include <trading_platform/adapters/socketio_transport_port.hpp>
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
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace trading_platform::adapters {

// ---------------------------------------------------------------------------
// Errors
// ---------------------------------------------------------------------------

// Why a configuration was refused, a frame or packet was dropped, or a gap was
// declared. Numeric values may be reported; never change or reuse them.
enum class XtsMdError : std::uint8_t {
    CONFIG_INSTRUMENTS_INVALID = 0,  // Empty, too many, invalid, duplicate, or not derivatives.
    CONFIG_IDENTITY_INVALID = 1,     // A producer, contract ID, or first sequence is zero.
    CONFIG_STALENESS_INVALID = 2,    // The staleness limit is negative.
    CONFIG_HEARTBEAT_INVALID = 3,    // The heartbeat timeout is not positive.
    CONFIG_ENCODING_INVALID = 4,  // Unknown encoding, or a divisor missing, extra, or not positive.
    CONFIG_FRAME_LIMIT_INVALID = 5,   // Zero or above max_xts_md_frames_per_pump.
    CONFIG_EVENT_NAMES_INVALID = 6,   // None, too many, empty, too long, or duplicate.
    CONFIG_CLOCK_OFFSET_INVALID = 7,  // The venue clock offset is beyond 14 hours.
    NOT_CONNECTED = 8,                // A frame other than CONNECTED outside a connection.
    DISCONNECTED = 9,                 // The transport reported the connection lost (gap).
    HEARTBEAT_TIMEOUT = 10,           // Silence longer than the heartbeat timeout (gap).
    RECONNECTED = 11,                 // A new connection without a reported loss (gap).
    FRAME_KIND_INVALID = 12,          // A frame kind outside SocketIoFrameKind (gap).
    EVENT_UNKNOWN = 13,               // An event whose name is not configured.
    ATTACHMENT_MISSING = 14,          // A configured event with no binary attachment.
    PACKET_TOO_SHORT = 15,            // Fewer bytes left than a packet header.
    COMPRESSION_FLAG_INVALID = 16,    // A compression flag other than 0 or 1.
    PACKET_OVERRUN = 17,              // A packet size runs past the attachment.
    INFLATE_FAILED = 18,              // The compressed payload is not valid raw DEFLATE.
    LENGTH_MISMATCH = 19,             // Size field, payload, and encoding layout disagree.
    CODE_IGNORED = 20,                // A message code that is counted, not decoded.
    HEADER_MISMATCH = 21,             // The message header disagrees with the packet header.
    VERSION_UNSUPPORTED = 22,         // A message version without a sequence number.
    DEPTH_COUNT_INVALID = 23,         // A market depth bid or ask count other than 5.
    TIME_INVALID = 24,                // A time at or above 2^32 seconds.
    INSTRUMENT_UNMAPPED = 25,         // No instrument for the segment and identifier.
    XTS_SEQUENCE_REGRESSION = 26,     // A venue sequence number below the last seen.
    EVENT_REFUSED = 27,               // The state refused every event of the packet.
    ADAPTER_FAILED = 28,              // An earlier error latched; every call fails.
};

inline constexpr std::uint8_t xts_md_error_count = 29;

constexpr std::string_view to_string(XtsMdError v) noexcept
{
    switch (v) {
    case XtsMdError::CONFIG_INSTRUMENTS_INVALID:
        return "CONFIG_INSTRUMENTS_INVALID";
    case XtsMdError::CONFIG_IDENTITY_INVALID:
        return "CONFIG_IDENTITY_INVALID";
    case XtsMdError::CONFIG_STALENESS_INVALID:
        return "CONFIG_STALENESS_INVALID";
    case XtsMdError::CONFIG_HEARTBEAT_INVALID:
        return "CONFIG_HEARTBEAT_INVALID";
    case XtsMdError::CONFIG_ENCODING_INVALID:
        return "CONFIG_ENCODING_INVALID";
    case XtsMdError::CONFIG_FRAME_LIMIT_INVALID:
        return "CONFIG_FRAME_LIMIT_INVALID";
    case XtsMdError::CONFIG_EVENT_NAMES_INVALID:
        return "CONFIG_EVENT_NAMES_INVALID";
    case XtsMdError::CONFIG_CLOCK_OFFSET_INVALID:
        return "CONFIG_CLOCK_OFFSET_INVALID";
    case XtsMdError::NOT_CONNECTED:
        return "NOT_CONNECTED";
    case XtsMdError::DISCONNECTED:
        return "DISCONNECTED";
    case XtsMdError::HEARTBEAT_TIMEOUT:
        return "HEARTBEAT_TIMEOUT";
    case XtsMdError::RECONNECTED:
        return "RECONNECTED";
    case XtsMdError::FRAME_KIND_INVALID:
        return "FRAME_KIND_INVALID";
    case XtsMdError::EVENT_UNKNOWN:
        return "EVENT_UNKNOWN";
    case XtsMdError::ATTACHMENT_MISSING:
        return "ATTACHMENT_MISSING";
    case XtsMdError::PACKET_TOO_SHORT:
        return "PACKET_TOO_SHORT";
    case XtsMdError::COMPRESSION_FLAG_INVALID:
        return "COMPRESSION_FLAG_INVALID";
    case XtsMdError::PACKET_OVERRUN:
        return "PACKET_OVERRUN";
    case XtsMdError::INFLATE_FAILED:
        return "INFLATE_FAILED";
    case XtsMdError::LENGTH_MISMATCH:
        return "LENGTH_MISMATCH";
    case XtsMdError::CODE_IGNORED:
        return "CODE_IGNORED";
    case XtsMdError::HEADER_MISMATCH:
        return "HEADER_MISMATCH";
    case XtsMdError::VERSION_UNSUPPORTED:
        return "VERSION_UNSUPPORTED";
    case XtsMdError::DEPTH_COUNT_INVALID:
        return "DEPTH_COUNT_INVALID";
    case XtsMdError::TIME_INVALID:
        return "TIME_INVALID";
    case XtsMdError::INSTRUMENT_UNMAPPED:
        return "INSTRUMENT_UNMAPPED";
    case XtsMdError::XTS_SEQUENCE_REGRESSION:
        return "XTS_SEQUENCE_REGRESSION";
    case XtsMdError::EVENT_REFUSED:
        return "EVENT_REFUSED";
    case XtsMdError::ADAPTER_FAILED:
        return "ADAPTER_FAILED";
    }
    return "INVALID";
}

// A value, or why there is none. Reading the value of a failure (or the error
// of a value) is a programming error and aborts in every build mode.
template <typename T> class XtsMdResult {
  public:
    XtsMdResult(T value) : state_{std::move(value)} {}
    XtsMdResult(XtsMdError error) : state_{error} {}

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

    XtsMdError error() const
    {
        const XtsMdError* e = std::get_if<XtsMdError>(&state_);
        if (e == nullptr) {
            std::abort();
        }
        return *e;
    }

  private:
    std::variant<T, XtsMdError> state_;
};

// ---------------------------------------------------------------------------
// Wire hypotheses (every one UNCONFIRMED)
// ---------------------------------------------------------------------------

inline constexpr std::string_view xts_md_unconfirmed_label = "UNCONFIRMED";

namespace xts_md_wire {

// Byte order (Q04, Q21; XTS-29).
inline constexpr std::uint32_t little_endian = 1;
// Packet header (Q04, Q21; XTS-29).
inline constexpr std::size_t packet_flag_offset = 0;
inline constexpr std::size_t packet_code_offset = 1;
inline constexpr std::size_t packet_segment_offset = 3;
inline constexpr std::size_t packet_instrument_offset = 5;
inline constexpr std::size_t packet_uncompressed_size_offset = 13;
inline constexpr std::size_t packet_compressed_size_offset = 15;
inline constexpr std::size_t plain_header_size = 15;
inline constexpr std::size_t compressed_header_size = 17;
inline constexpr std::uint8_t flag_plain = 0;
inline constexpr std::uint8_t flag_raw_deflate = 1;
// Message codes (Q04, Q21; XTS-29).
inline constexpr std::uint16_t code_touchline = 1501;
inline constexpr std::uint16_t code_market_depth = 1502;
// Message header, offsets from the start of the payload (Q04, Q21; XTS-29).
inline constexpr std::size_t message_code_offset = 0;
inline constexpr std::size_t message_version_offset = 2;
inline constexpr std::size_t message_sequence_offset = 14;
inline constexpr std::size_t message_segment_offset = 26;
inline constexpr std::size_t message_instrument_offset = 28;
inline constexpr std::size_t message_exchange_time_offset = 32;
inline constexpr std::size_t message_body_offset = 40;
inline constexpr std::uint16_t min_message_version = 4;
// Depth rows: size i64 at 0, price at 8 (Q04, Q21; XTS-29).
inline constexpr std::size_t row_size_offset = 0;
inline constexpr std::size_t row_price_offset = 8;
inline constexpr std::size_t row_bytes_binary64 = 22;
inline constexpr std::size_t row_bytes_int32 = 18;
inline constexpr std::size_t depth_levels = 5;
inline constexpr std::size_t depth_count_bytes = 4;
// Trade block from the last update time on, binary64 encoding (Q04, Q21;
// XTS-29).
inline constexpr std::size_t binary64_last_price_offset = 8;
inline constexpr std::size_t binary64_last_quantity_offset = 16;
inline constexpr std::size_t binary64_volume_offset = 40;
inline constexpr std::size_t binary64_trade_time_offset = 56;
inline constexpr std::size_t binary64_trade_block_bytes = 120;
// Trade block, integer-with-divisor encoding (Q04, Q21; XTS-29).
inline constexpr std::size_t int32_last_price_offset = 8;
inline constexpr std::size_t int32_last_quantity_offset = 12;
inline constexpr std::size_t int32_volume_offset = 36;
inline constexpr std::size_t int32_trade_time_offset = 48;
inline constexpr std::size_t int32_trade_block_bytes = 84;
// Message sizes (Q04, Q21; XTS-29).
inline constexpr std::size_t touchline_size_binary64 = 204;
inline constexpr std::size_t market_depth_size_binary64 = 432;
inline constexpr std::size_t touchline_size_int32 = 160;
inline constexpr std::size_t market_depth_size_int32 = 348;
// Times: seconds since 1980-01-01 on the venue's wall clock (Q04, Q21;
// XTS-29). The Unix time of 1980-01-01T00:00:00 is 315532800 s.
inline constexpr std::uint32_t epoch_1980_unix_seconds = 315'532'800;
// The derivatives segment, the only one this ticket maps (Q04, Q21; XTS-29).
inline constexpr std::uint32_t segment_derivatives = 2;

}  // namespace xts_md_wire

// One wire hypothesis: its name, its value, its label, the open questions it
// stands for, and the questionnaire items that ask the venue about it. An
// empty second entry is unused.
struct XtsMdWireCitation {
    std::string_view name;
    std::uint32_t value;
    std::string_view label;
    std::array<std::string_view, 2> open_questions;
    std::array<std::string_view, 2> questionnaire_items;
};

inline constexpr std::size_t xts_md_wire_citation_count = 43;

namespace detail_xts_md {
constexpr XtsMdWireCitation cite(std::string_view name, std::size_t value) noexcept
{
    return XtsMdWireCitation{name,
                             static_cast<std::uint32_t>(value),
                             xts_md_unconfirmed_label,
                             {"Q04", "Q21"},
                             {"XTS-29", ""}};
}

// The size of a message from its parts.
constexpr std::size_t touchline_size(std::size_t row, std::size_t trade_block) noexcept
{
    return xts_md_wire::message_body_offset + 2 * row + trade_block;
}
constexpr std::size_t market_depth_size(std::size_t row, std::size_t trade_block) noexcept
{
    return xts_md_wire::message_body_offset +
           2 * (xts_md_wire::depth_count_bytes + xts_md_wire::depth_levels * row) + 2 * row +
           trade_block;
}
}  // namespace detail_xts_md

inline constexpr std::array<XtsMdWireCitation, xts_md_wire_citation_count> xts_md_wire_citations{{
    detail_xts_md::cite("little_endian", xts_md_wire::little_endian),
    detail_xts_md::cite("packet_flag_offset", xts_md_wire::packet_flag_offset),
    detail_xts_md::cite("packet_code_offset", xts_md_wire::packet_code_offset),
    detail_xts_md::cite("packet_segment_offset", xts_md_wire::packet_segment_offset),
    detail_xts_md::cite("packet_instrument_offset", xts_md_wire::packet_instrument_offset),
    detail_xts_md::cite("packet_uncompressed_size_offset",
                        xts_md_wire::packet_uncompressed_size_offset),
    detail_xts_md::cite("packet_compressed_size_offset",
                        xts_md_wire::packet_compressed_size_offset),
    detail_xts_md::cite("plain_header_size", xts_md_wire::plain_header_size),
    detail_xts_md::cite("compressed_header_size", xts_md_wire::compressed_header_size),
    detail_xts_md::cite("flag_plain", xts_md_wire::flag_plain),
    detail_xts_md::cite("flag_raw_deflate", xts_md_wire::flag_raw_deflate),
    detail_xts_md::cite("code_touchline", xts_md_wire::code_touchline),
    detail_xts_md::cite("code_market_depth", xts_md_wire::code_market_depth),
    detail_xts_md::cite("message_code_offset", xts_md_wire::message_code_offset),
    detail_xts_md::cite("message_version_offset", xts_md_wire::message_version_offset),
    detail_xts_md::cite("message_sequence_offset", xts_md_wire::message_sequence_offset),
    detail_xts_md::cite("message_segment_offset", xts_md_wire::message_segment_offset),
    detail_xts_md::cite("message_instrument_offset", xts_md_wire::message_instrument_offset),
    detail_xts_md::cite("message_exchange_time_offset", xts_md_wire::message_exchange_time_offset),
    detail_xts_md::cite("message_body_offset", xts_md_wire::message_body_offset),
    detail_xts_md::cite("min_message_version", xts_md_wire::min_message_version),
    detail_xts_md::cite("row_size_offset", xts_md_wire::row_size_offset),
    detail_xts_md::cite("row_price_offset", xts_md_wire::row_price_offset),
    detail_xts_md::cite("row_bytes_binary64", xts_md_wire::row_bytes_binary64),
    detail_xts_md::cite("row_bytes_int32", xts_md_wire::row_bytes_int32),
    detail_xts_md::cite("depth_levels", xts_md_wire::depth_levels),
    detail_xts_md::cite("depth_count_bytes", xts_md_wire::depth_count_bytes),
    detail_xts_md::cite("binary64_last_price_offset", xts_md_wire::binary64_last_price_offset),
    detail_xts_md::cite("binary64_last_quantity_offset",
                        xts_md_wire::binary64_last_quantity_offset),
    detail_xts_md::cite("binary64_volume_offset", xts_md_wire::binary64_volume_offset),
    detail_xts_md::cite("binary64_trade_time_offset", xts_md_wire::binary64_trade_time_offset),
    detail_xts_md::cite("binary64_trade_block_bytes", xts_md_wire::binary64_trade_block_bytes),
    detail_xts_md::cite("int32_last_price_offset", xts_md_wire::int32_last_price_offset),
    detail_xts_md::cite("int32_last_quantity_offset", xts_md_wire::int32_last_quantity_offset),
    detail_xts_md::cite("int32_volume_offset", xts_md_wire::int32_volume_offset),
    detail_xts_md::cite("int32_trade_time_offset", xts_md_wire::int32_trade_time_offset),
    detail_xts_md::cite("int32_trade_block_bytes", xts_md_wire::int32_trade_block_bytes),
    detail_xts_md::cite("touchline_size_binary64", xts_md_wire::touchline_size_binary64),
    detail_xts_md::cite("market_depth_size_binary64", xts_md_wire::market_depth_size_binary64),
    detail_xts_md::cite("touchline_size_int32", xts_md_wire::touchline_size_int32),
    detail_xts_md::cite("market_depth_size_int32", xts_md_wire::market_depth_size_int32),
    detail_xts_md::cite("epoch_1980_unix_seconds", xts_md_wire::epoch_1980_unix_seconds),
    detail_xts_md::cite("segment_derivatives", xts_md_wire::segment_derivatives),
}};

// The sizes follow from the parts (change log 1.160-1.162 section 2; the
// binary64 sizes were also measured on 2026-10-06).
static_assert(detail_xts_md::touchline_size(xts_md_wire::row_bytes_binary64,
                                            xts_md_wire::binary64_trade_block_bytes) ==
              xts_md_wire::touchline_size_binary64);
static_assert(detail_xts_md::market_depth_size(xts_md_wire::row_bytes_binary64,
                                               xts_md_wire::binary64_trade_block_bytes) ==
              xts_md_wire::market_depth_size_binary64);
static_assert(detail_xts_md::touchline_size(xts_md_wire::row_bytes_int32,
                                            xts_md_wire::int32_trade_block_bytes) ==
              xts_md_wire::touchline_size_int32);
static_assert(detail_xts_md::market_depth_size(xts_md_wire::row_bytes_int32,
                                               xts_md_wire::int32_trade_block_bytes) ==
              xts_md_wire::market_depth_size_int32);
static_assert(xts_md_wire::compressed_header_size ==
              xts_md_wire::packet_compressed_size_offset + 2);
static_assert(xts_md_wire::plain_header_size == xts_md_wire::packet_uncompressed_size_offset + 2);

// ---------------------------------------------------------------------------
// Decoded packets
// ---------------------------------------------------------------------------

// How prices are sent. Numeric values may be reported; never change or reuse
// them. The encoding is configuration: a packet cannot say which it uses.
enum class XtsPriceEncoding : std::uint8_t {
    BINARY64 = 0,       // IEEE 754 binary64 (the older build).
    INT32_DIVISOR = 1,  // A 32-bit integer divided by the segment's divisor.
};

inline constexpr std::uint8_t xts_price_encoding_count = 2;

constexpr std::string_view to_string(XtsPriceEncoding v) noexcept
{
    switch (v) {
    case XtsPriceEncoding::BINARY64:
        return "BINARY64";
    case XtsPriceEncoding::INT32_DIVISOR:
        return "INT32_DIVISOR";
    }
    return "INVALID";
}

// One framed packet of an attachment: its header fields and its payload as
// sent. `deflated` is true when the payload is raw DEFLATE (flag 1). `size`
// counts the header and the payload.
struct XtsMdFramedPacket {
    bool deflated;
    std::uint16_t code;
    std::int16_t exchange_segment;
    std::int32_t instrument_id;
    std::uint16_t uncompressed_size;
    std::span<const std::uint8_t> payload;
    std::size_t size;
};

// A price as decoded: nullopt when it is NaN, infinite, not positive, or out
// of range (flagged invalid downstream).
using XtsMdPrice = std::optional<domain::Price>;

// One depth row as decoded.
struct XtsMdLevel {
    XtsMdPrice price;
    domain::Quantity size{0};

    friend bool operator==(const XtsMdLevel&, const XtsMdLevel&) = default;
};

// One decoded 1501 or 1502 message. A 1501 fills level one of each side only;
// `levels` is 1 for 1501 and 5 for 1502. Times are raw venue seconds since
// 1980-01-01 (checked below 2^32).
struct XtsMdPacket {
    std::uint16_t code = 0;
    std::int16_t exchange_segment = 0;
    std::int32_t instrument_id = 0;
    std::uint64_t xts_sequence = 0;
    std::uint32_t exchange_time_seconds = 0;
    std::size_t levels = 0;
    std::array<XtsMdLevel, xts_md_wire::depth_levels> bids{};
    std::array<XtsMdLevel, xts_md_wire::depth_levels> asks{};
    XtsMdPrice last_price;
    domain::Quantity last_quantity{0};
    domain::Quantity cumulative_volume{0};
    std::uint32_t last_trade_time_seconds = 0;

    friend bool operator==(const XtsMdPacket&, const XtsMdPacket&) = default;
};

// Frames the first packet of `bytes` (see the rules above). Pure.
[[nodiscard]] XtsMdResult<XtsMdFramedPacket>
next_packet(std::span<const std::uint8_t> bytes) noexcept;

// Decodes one framed packet. `scratch` receives the inflated payload and must
// hold at least the uncompressed size; `divisor` is the segment's divisor
// (used only for INT32_DIVISOR; it must then be positive). Pure: no state, no
// clock.
[[nodiscard]] XtsMdResult<XtsMdPacket> decode_packet(const XtsMdFramedPacket& packet,
                                                     XtsPriceEncoding encoding,
                                                     std::int32_t divisor,
                                                     std::span<std::uint8_t> scratch) noexcept;

// The domain price of a binary64 bit pattern, rounded half away from zero to
// 0.0001, or nullopt when it is NaN, infinite, not positive, or out of range.
[[nodiscard]] XtsMdPrice decode_price_binary64(std::uint64_t bits) noexcept;

// The domain price of raw / divisor, rounded half away from zero to 0.0001,
// or nullopt when it is not positive or the divisor is not positive.
[[nodiscard]] XtsMdPrice decode_price_int32(std::int32_t raw, std::int32_t divisor) noexcept;

// The UTC time of `seconds` since 1980-01-01 on a venue wall clock that is
// `venue_clock_offset` ahead of UTC, or nullopt on overflow.
[[nodiscard]] std::optional<domain::Timestamp>
xts_md_venue_time(std::uint32_t seconds, domain::Duration venue_clock_offset) noexcept;

// ---------------------------------------------------------------------------
// Injected configuration (ADR-0004 E3)
// ---------------------------------------------------------------------------

inline constexpr std::size_t max_xts_md_instruments = 100'000;
inline constexpr std::size_t max_xts_md_frames_per_pump = 1'000'000;
inline constexpr std::size_t max_xts_md_event_names = 16;
inline constexpr std::size_t max_xts_md_event_name_length = 64;
// 14 hours: the largest offset of any civil time zone from UTC.
inline constexpr std::int64_t max_xts_md_clock_offset_ns = 14LL * 3600 * 1'000'000'000;

// One entry of the instrument table: a venue key and the platform instrument
// it stands for (filled at run time; tests use synthetic keys only).
struct XtsMdInstrumentMapping {
    std::int16_t exchange_segment;
    std::int32_t instrument_id;
    domain::InstrumentId instrument;

    friend bool operator==(const XtsMdInstrumentMapping&, const XtsMdInstrumentMapping&) = default;
};

// The price divisor of one segment (INT32_DIVISOR only).
struct XtsMdPriceDivisor {
    std::int16_t exchange_segment;
    std::int32_t divisor;

    friend bool operator==(const XtsMdPriceDivisor&, const XtsMdPriceDivisor&) = default;
};

// Every field is required; there are no defaults, because no value is
// confirmed.
struct XtsMarketDataConfig {
    // 1..max_xts_md_instruments entries, each in the derivatives segment; every
    // identifier positive, every instrument valid; no key or instrument twice.
    std::vector<XtsMdInstrumentMapping> instruments;
    // Names of the binary events to decode (H8: injected, never written in
    // code); 1..max_xts_md_event_names distinct, non-empty names.
    std::vector<std::string> event_names;
    // How prices are sent, and (INT32_DIVISOR only) one positive divisor for
    // each segment of the table and no other; BINARY64 takes none.
    XtsPriceEncoding encoding;
    std::vector<XtsMdPriceDivisor> divisors;
    // How far the venue's wall clock is ahead of UTC (19800 s for IST); at
    // most 14 hours either way.
    domain::Duration venue_clock_offset;
    // Identity of the contracts the adapter produces (events and snapshots).
    domain::ProducerId producer;
    domain::ContractId first_contract_id;
    domain::SequenceNumber first_sequence;
    // Longest age before a snapshot is stale; not negative.
    domain::Duration max_staleness;
    // Longest silence (no frame of any kind) before the stream is treated as
    // lost (Q04; XTS-22). Must be positive.
    domain::Duration heartbeat_timeout;
    // Most frames one pump() reads, 1..max_xts_md_frames_per_pump.
    std::size_t max_frames_per_pump;
    // Optional observer of applied feed events, unchanged packets, and gaps
    // (TPLAT-086); it must outlive the adapter. Null: none. The only field
    // with a default: having no observer is the behaviour of TPLAT-085.
    market_data::MarketEventSink* sink = nullptr;
};

// ---------------------------------------------------------------------------
// Outcomes
// ---------------------------------------------------------------------------

// What one frame (or one liveness check) did. Numeric values may be reported;
// never change or reuse them.
enum class XtsMdFrameOutcome : std::uint8_t {
    APPLIED = 0,         // At least one event was applied.
    NO_EVENT = 1,        // Nothing to apply (connection, keep-alive, unchanged, ignored).
    DROPPED = 2,         // The frame or a packet was refused; `fault` says why.
    GAP = 3,             // The stream lost continuity; `fault` says why.
    ADAPTER_FAILED = 4,  // The adapter is latched; `error` says why.
};

inline constexpr std::uint8_t xts_md_frame_outcome_count = 5;

constexpr std::string_view to_string(XtsMdFrameOutcome v) noexcept
{
    switch (v) {
    case XtsMdFrameOutcome::APPLIED:
        return "APPLIED";
    case XtsMdFrameOutcome::NO_EVENT:
        return "NO_EVENT";
    case XtsMdFrameOutcome::DROPPED:
        return "DROPPED";
    case XtsMdFrameOutcome::GAP:
        return "GAP";
    case XtsMdFrameOutcome::ADAPTER_FAILED:
        return "ADAPTER_FAILED";
    }
    return "INVALID";
}

// The result of one frame. A frame may carry many packets: the outcome is
// APPLIED when any event was applied, else DROPPED when any packet (or the
// frame) was refused, else NO_EVENT. `fault` is the first refusal (or the gap
// reason). `error` is the first market-data refusal of an event, or the
// latching error when ADAPTER_FAILED.
struct XtsMdFrameReport {
    XtsMdFrameOutcome outcome;
    std::uint32_t packets_applied;
    std::uint32_t packets_unchanged;
    std::uint32_t packets_ignored;
    std::uint32_t packets_dropped;
    std::uint32_t events_applied;
    std::uint32_t events_dropped;
    std::optional<XtsMdError> fault;
    std::optional<market_data::MarketDataError> error;

    friend bool operator==(const XtsMdFrameReport&, const XtsMdFrameReport&) = default;
};

// Totals of one pump() call.
struct XtsMdPumpReport {
    std::uint64_t frames;
    std::uint64_t frames_dropped;
    std::uint64_t gaps;
    std::uint64_t packets_applied;
    std::uint64_t packets_unchanged;
    std::uint64_t packets_ignored;
    std::uint64_t packets_dropped;
    std::uint64_t events_applied;
    std::uint64_t events_dropped;

    friend bool operator==(const XtsMdPumpReport&, const XtsMdPumpReport&) = default;
};

// The report of one pump() call, or the error that latched the adapter.
// Frames handled before a latching error stay handled. Reading the report of a
// failed result (or the error of a successful one) aborts in every build mode.
class XtsMdPumpResult {
  public:
    XtsMdPumpResult(XtsMdPumpReport report) : state_{report} {}
    XtsMdPumpResult(market_data::MarketDataError error) : state_{error} {}

    bool has_value() const noexcept { return std::holds_alternative<XtsMdPumpReport>(state_); }

    const XtsMdPumpReport& report() const
    {
        const auto* v = std::get_if<XtsMdPumpReport>(&state_);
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
    std::variant<XtsMdPumpReport, market_data::MarketDataError> state_;
};

// ---------------------------------------------------------------------------
// XtsMarketDataAdapter
// ---------------------------------------------------------------------------

class XtsMarketDataAdapter final : public market_data::MarketDataPort {
  public:
    // Validates the configuration. The clock must outlive the adapter; it is
    // only read.
    [[nodiscard]] static XtsMdResult<XtsMarketDataAdapter>
    create(XtsMarketDataConfig config, const domain::Clock& clock) noexcept;

    [[nodiscard]] std::optional<market_data::MarketDataError>
    subscribe(domain::InstrumentId instrument) noexcept override;

    // Applies one observation, as for the recorded source. It never ends the
    // wait for fresh data after a gap: only a packet does.
    [[nodiscard]] std::optional<market_data::MarketDataError>
    on_event(const domain::MarketEvent& event) noexcept override;

    [[nodiscard]] market_data::MarketStateResult
    snapshot(domain::InstrumentId instrument) noexcept override;

    // Handles one frame at one clock reading.
    [[nodiscard]] XtsMdFrameReport translate_frame(const SocketIoFrame& frame) noexcept;

    // Reads one clock reading, then polls the transport and handles frames
    // until none is pending or max_frames_per_pump were read.
    [[nodiscard]] XtsMdPumpResult pump(SocketIoTransportPort& transport) noexcept;

    // Checks the heartbeat deadline without a frame: NO_EVENT while the
    // stream is open and within the deadline, a GAP when the deadline passed,
    // and DROPPED (NOT_CONNECTED) while no connection is open.
    [[nodiscard]] XtsMdFrameReport check_liveness() noexcept;

    // Digest of every dispatched event and produced snapshot so far.
    std::optional<domain::Sha256Digest> digest() const noexcept;

    bool connected() const noexcept { return connected_; }
    bool failed() const noexcept { return failure_.has_value(); }
    std::optional<market_data::MarketDataError> failure() const noexcept { return failure_; }
    std::uint64_t events_applied() const noexcept { return events_applied_; }
    std::uint64_t events_dropped() const noexcept { return events_dropped_; }
    std::uint64_t gaps() const noexcept { return gaps_; }
    // Observations not emitted because they were older than the last applied.
    std::uint64_t stale_suppressed() const noexcept { return stale_suppressed_; }
    // Frames or packets dropped, codes ignored, or gaps declared for one reason.
    std::uint64_t count(XtsMdError reason) const noexcept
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

    // The last BEST_BID or BEST_ASK applied for an instrument.
    struct QuoteMemory {
        XtsMdPrice price;
        domain::Quantity size{0};
        std::uint32_t exchange_time_seconds = 0;
    };

    // The last TRADE applied for an instrument.
    struct TradeMemory {
        std::int64_t cumulative_volume = 0;
        std::uint32_t trade_time_seconds = 0;
    };

    struct InstrumentState {
        PriceSlot trade;
        PriceSlot bid;
        PriceSlot ask;
        std::optional<domain::SequenceNumber> last_feed_sequence;
        std::optional<domain::Timestamp> last_receive_time;
        bool in_sequence = true;
        bool awaiting_fresh = false;
        std::optional<TradeMemory> last_trade;
        std::optional<QuoteMemory> last_bid;
        std::optional<QuoteMemory> last_ask;
        // The last venue sequence number per code (1501, 1502).
        std::array<std::optional<std::uint64_t>, 2> xts_sequence;
    };

    struct VenueKey {
        std::int16_t exchange_segment;
        std::int32_t instrument_id;

        friend auto operator<=>(const VenueKey&, const VenueKey&) = default;
    };

    XtsMarketDataAdapter(XtsMarketDataConfig config, const domain::Clock& clock,
                         std::map<VenueKey, domain::InstrumentId> table,
                         std::map<std::int16_t, std::int32_t> divisors,
                         std::vector<std::uint8_t> scratch);

    market_data::MarketDataError latch(market_data::MarketDataError error) noexcept;
    std::optional<market_data::MarketDataError> observe(domain::Timestamp now) noexcept;
    std::optional<domain::ContractHeader> next_header(domain::Timestamp produced_at) noexcept;
    std::optional<market_data::MarketDataError>
    dispatch(const domain::MarketEvent& event, domain::Timestamp now, bool from_feed) noexcept;
    std::optional<market_data::MarketDataError>
    apply(const domain::MarketEvent& event, domain::Timestamp now, bool from_feed) noexcept;
    XtsMdFrameReport handle(const SocketIoFrame& frame, domain::Timestamp now) noexcept;
    XtsMdFrameReport handle_event(const SocketIoFrame& frame, domain::Timestamp now) noexcept;
    // Decodes and applies one framed packet into `r`.
    void handle_packet(const XtsMdFramedPacket& packet, domain::Timestamp now,
                       XtsMdFrameReport& r) noexcept;
    void drop_packet(XtsMdError reason, XtsMdFrameReport& r) noexcept;
    XtsMdFrameReport gap(XtsMdError reason, bool open) noexcept;
    XtsMdFrameReport dropped(XtsMdError reason) noexcept;
    XtsMdFrameReport failed_report() const noexcept;
    bool heartbeat_expired(domain::Timestamp now) const noexcept;
    bool configured_event(std::string_view name) const noexcept;

    XtsMarketDataConfig config_;
    const domain::Clock* clock_;
    std::map<VenueKey, domain::InstrumentId> table_;
    std::map<std::int16_t, std::int32_t> divisors_;
    std::vector<std::uint8_t> scratch_;
    std::optional<std::uint64_t> next_contract_id_;
    std::optional<domain::SequenceNumber> next_sequence_;

    std::map<std::uint64_t, InstrumentState> instruments_;
    audit::Sha256 hasher_;
    std::uint64_t events_applied_ = 0;
    std::uint64_t events_dropped_ = 0;
    std::uint64_t gaps_ = 0;
    std::uint64_t stale_suppressed_ = 0;
    std::array<std::uint64_t, xts_md_error_count> fault_counts_{};
    std::optional<domain::Timestamp> latest_time_;
    std::optional<domain::Timestamp> last_alive_;
    bool connected_ = false;
    std::optional<market_data::MarketDataError> failure_;
};

}  // namespace trading_platform::adapters
