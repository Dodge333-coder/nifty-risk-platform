// Offline Symphony XTS Market Data API binary-feed adapter (TPLAT-085). See
// include/trading_platform/adapters/xts_market_data_adapter.hpp for the rules.

#include <trading_platform/adapters/raw_inflate.hpp>
#include <trading_platform/adapters/socketio_transport_port.hpp>
#include <trading_platform/adapters/xts_market_data_adapter.hpp>
#include <trading_platform/audit/sha256.hpp>
#include <trading_platform/domain/contracts.hpp>
#include <trading_platform/domain/primitives.hpp>
#include <trading_platform/market_data/market_data_port.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace trading_platform::adapters {

namespace d = domain;
namespace w = xts_md_wire;
using market_data::MarketDataError;
using market_data::MarketStateResult;

static_assert(std::numeric_limits<double>::is_iec559 && sizeof(double) == 8);

namespace {

// ---------------------------------------------------------------------------
// Little-endian reads (the caller has checked the size)
// ---------------------------------------------------------------------------

std::uint16_t read_u16(std::span<const std::uint8_t> b, std::size_t at) noexcept
{
    return static_cast<std::uint16_t>(b[at] | (b[at + 1] << 8));
}

std::uint32_t read_u32(std::span<const std::uint8_t> b, std::size_t at) noexcept
{
    return static_cast<std::uint32_t>(b[at]) | (static_cast<std::uint32_t>(b[at + 1]) << 8) |
           (static_cast<std::uint32_t>(b[at + 2]) << 16) |
           (static_cast<std::uint32_t>(b[at + 3]) << 24);
}

std::uint64_t read_u64(std::span<const std::uint8_t> b, std::size_t at) noexcept
{
    return static_cast<std::uint64_t>(read_u32(b, at)) |
           (static_cast<std::uint64_t>(read_u32(b, at + 4)) << 32);
}

// Two's-complement reinterpretation (modular conversion, well defined in C++20).
std::int16_t read_i16(std::span<const std::uint8_t> b, std::size_t at) noexcept
{
    return static_cast<std::int16_t>(read_u16(b, at));
}

std::int32_t read_i32(std::span<const std::uint8_t> b, std::size_t at) noexcept
{
    return static_cast<std::int32_t>(read_u32(b, at));
}

std::int64_t read_i64(std::span<const std::uint8_t> b, std::size_t at) noexcept
{
    return static_cast<std::int64_t>(read_u64(b, at));
}

bool known_encoding(XtsPriceEncoding encoding) noexcept
{
    switch (encoding) {
    case XtsPriceEncoding::BINARY64:
    case XtsPriceEncoding::INT32_DIVISOR:
        return true;
    }
    return false;
}

bool known_type(d::MarketEventType type) noexcept
{
    switch (type) {
    case d::MarketEventType::TRADE:
    case d::MarketEventType::BEST_BID:
    case d::MarketEventType::BEST_ASK:
        return true;
    }
    return false;
}

bool decoded_code(std::uint16_t code) noexcept
{
    return code == w::code_touchline || code == w::code_market_depth;
}

// The slot of a decoded code in InstrumentState::xts_sequence.
std::size_t code_slot(std::uint16_t code) noexcept { return code == w::code_touchline ? 0u : 1u; }

// The layout of one encoding.
struct Layout {
    std::size_t row_bytes;
    std::size_t last_price_offset;
    std::size_t last_quantity_offset;
    std::size_t volume_offset;
    std::size_t trade_time_offset;
    std::size_t touchline_size;
    std::size_t market_depth_size;
};

Layout layout(XtsPriceEncoding encoding) noexcept
{
    if (encoding == XtsPriceEncoding::BINARY64) {
        return Layout{w::row_bytes_binary64,
                      w::binary64_last_price_offset,
                      w::binary64_last_quantity_offset,
                      w::binary64_volume_offset,
                      w::binary64_trade_time_offset,
                      w::touchline_size_binary64,
                      w::market_depth_size_binary64};
    }
    return Layout{
        w::row_bytes_int32,        w::int32_last_price_offset, w::int32_last_quantity_offset,
        w::int32_volume_offset,    w::int32_trade_time_offset, w::touchline_size_int32,
        w::market_depth_size_int32};
}

// Seconds below 2^32 (TIME_INVALID otherwise).
constexpr std::uint64_t time_limit = std::uint64_t{1} << 32;

// The largest message, the size of the inflate buffer.
constexpr std::size_t max_message_size = w::market_depth_size_binary64;
static_assert(max_message_size >= w::touchline_size_binary64 &&
              max_message_size >= w::touchline_size_int32 &&
              max_message_size >= w::market_depth_size_int32);

// ---------------------------------------------------------------------------
// Canonical encodings (the layout of the recorded source's
// encode_market_event() and encode_market_state(), version 1)
// ---------------------------------------------------------------------------

constexpr std::uint8_t encoding_version = 1;
constexpr std::uint8_t event_record_tag = 1;
constexpr std::uint8_t state_record_tag = 2;

void put_u8(std::vector<std::uint8_t>& out, std::uint8_t v) { out.push_back(v); }

void put_u64(std::vector<std::uint8_t>& out, std::uint64_t v)
{
    for (int i = 0; i < 8; ++i) {
        out.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
    }
}

void put_i64(std::vector<std::uint8_t>& out, std::int64_t v)
{
    put_u64(out, static_cast<std::uint64_t>(v));
}

void put_header(std::vector<std::uint8_t>& out, const d::ContractHeader& header)
{
    put_u64(out, header.id().value());
    put_u64(out, header.producer().value());
    put_u64(out, header.sequence().value());
    put_i64(out, header.produced_at().nanoseconds_since_epoch());
}

std::vector<std::uint8_t> encode_event(const d::MarketEvent& event,
                                       std::optional<MarketDataError> outcome)
{
    std::vector<std::uint8_t> out;
    out.reserve(96);
    put_u8(out, event_record_tag);
    put_u8(out, encoding_version);
    put_header(out, event.header());
    put_u64(out, event.instrument().value());
    put_u8(out, static_cast<std::uint8_t>(event.type()));
    put_i64(out, event.price().units());
    put_i64(out, event.size().value());
    put_i64(out, event.exchange_time().nanoseconds_since_epoch());
    put_i64(out, event.receive_time().nanoseconds_since_epoch());
    put_u64(out, event.feed_sequence().value());
    put_u8(out, outcome ? static_cast<std::uint8_t>(1u + static_cast<unsigned>(*outcome))
                        : std::uint8_t{0});
    return out;
}

std::vector<std::uint8_t> encode_state(const d::MarketState& state)
{
    std::vector<std::uint8_t> out;
    out.reserve(80);
    put_u8(out, state_record_tag);
    put_u8(out, encoding_version);
    put_header(out, state.header());
    put_u64(out, state.instrument().value());
    if (state.last_valid_price()) {
        put_u8(out, 1);
        put_i64(out, state.last_valid_price()->units());
    } else {
        put_u8(out, 0);
    }
    put_i64(out, state.as_of().nanoseconds_since_epoch());
    put_i64(out, state.age().nanoseconds());
    put_u8(out, state.validity().price_valid ? 1 : 0);
    put_u8(out, state.validity().in_sequence ? 1 : 0);
    put_u8(out, state.validity().not_crossed ? 1 : 0);
    return out;
}

void hash_record(audit::Sha256& hasher, const std::vector<std::uint8_t>& bytes)
{
    const auto size = static_cast<std::uint32_t>(bytes.size());
    const std::uint8_t prefix[4] = {
        static_cast<std::uint8_t>(size),
        static_cast<std::uint8_t>(size >> 8),
        static_cast<std::uint8_t>(size >> 16),
        static_cast<std::uint8_t>(size >> 24),
    };
    hasher.update(std::span<const std::uint8_t>{prefix});
    hasher.update(std::span<const std::uint8_t>{bytes});
}

XtsMdFrameReport report(XtsMdFrameOutcome outcome) noexcept
{
    return XtsMdFrameReport{outcome, 0, 0, 0, 0, 0, 0, std::nullopt, std::nullopt};
}

}  // namespace

// ---------------------------------------------------------------------------
// Decoding
// ---------------------------------------------------------------------------

XtsMdPrice decode_price_binary64(std::uint64_t bits) noexcept
{
    const double value = std::bit_cast<double>(bits);
    if (!std::isfinite(value) || !(value > 0.0)) {
        return std::nullopt;
    }
    // The product is rounded to the nearest double; the half-away rounding
    // below then lands on the nearest 0.0001 for every price the venue can
    // send (a few significant digits).
    const double scaled = value * static_cast<double>(d::Price::units_per_whole);
    // 2^63: every smaller non-negative double converts to int64 exactly.
    constexpr double limit = 9'223'372'036'854'775'808.0;
    if (!(scaled < limit)) {
        return std::nullopt;
    }
    double whole = 0.0;
    const double fraction = std::modf(scaled, &whole);
    auto units = static_cast<std::int64_t>(whole);
    if (fraction >= 0.5) {
        if (units == std::numeric_limits<std::int64_t>::max()) {
            return std::nullopt;
        }
        ++units;
    }
    if (units <= 0) {
        return std::nullopt;  // Below half a unit: not a positive price.
    }
    return d::Price::from_units(units);
}

XtsMdPrice decode_price_int32(std::int32_t raw, std::int32_t divisor) noexcept
{
    if (raw <= 0 || divisor <= 0) {
        return std::nullopt;
    }
    // raw * 10000 < 2^31 * 2^14: no overflow in int64.
    const std::int64_t numerator = static_cast<std::int64_t>(raw) * d::Price::units_per_whole;
    std::int64_t units = numerator / divisor;
    const std::int64_t remainder = numerator % divisor;
    if (2 * remainder >= divisor) {
        ++units;  // Half away from zero (both operands are positive).
    }
    if (units <= 0) {
        return std::nullopt;
    }
    return d::Price::from_units(units);
}

std::optional<d::Timestamp> xts_md_venue_time(std::uint32_t seconds,
                                              d::Duration venue_clock_offset) noexcept
{
    // Below (2^32 + 315532800) * 10^9 < 2^63: the product cannot overflow.
    const std::int64_t local_ns = (static_cast<std::int64_t>(seconds) +
                                   static_cast<std::int64_t>(w::epoch_1980_unix_seconds)) *
                                  1'000'000'000;
    if (venue_clock_offset.nanoseconds() == std::numeric_limits<std::int64_t>::min()) {
        return std::nullopt;  // Its negation does not exist.
    }
    return d::Timestamp{local_ns}.checked_add(d::Duration{-venue_clock_offset.nanoseconds()});
}

XtsMdResult<XtsMdFramedPacket> next_packet(std::span<const std::uint8_t> bytes) noexcept
{
    if (bytes.size() < w::plain_header_size) {
        return XtsMdError::PACKET_TOO_SHORT;
    }
    const std::uint8_t flag = bytes[w::packet_flag_offset];
    if (flag != w::flag_plain && flag != w::flag_raw_deflate) {
        return XtsMdError::COMPRESSION_FLAG_INVALID;
    }
    const bool compressed = flag == w::flag_raw_deflate;
    const std::size_t header = compressed ? w::compressed_header_size : w::plain_header_size;
    if (bytes.size() < header) {
        return XtsMdError::PACKET_TOO_SHORT;
    }
    const std::uint16_t uncompressed = read_u16(bytes, w::packet_uncompressed_size_offset);
    const std::size_t payload =
        compressed ? read_u16(bytes, w::packet_compressed_size_offset) : uncompressed;
    if (bytes.size() - header < payload) {
        return XtsMdError::PACKET_OVERRUN;
    }
    return XtsMdFramedPacket{compressed,
                             read_u16(bytes, w::packet_code_offset),
                             read_i16(bytes, w::packet_segment_offset),
                             read_i32(bytes, w::packet_instrument_offset),
                             uncompressed,
                             bytes.subspan(header, payload),
                             header + payload};
}

XtsMdResult<XtsMdPacket> decode_packet(const XtsMdFramedPacket& packet, XtsPriceEncoding encoding,
                                       std::int32_t divisor,
                                       std::span<std::uint8_t> scratch) noexcept
{
    if (!decoded_code(packet.code)) {
        return XtsMdError::CODE_IGNORED;
    }
    if (!known_encoding(encoding) ||
        (encoding == XtsPriceEncoding::INT32_DIVISOR && divisor <= 0)) {
        return XtsMdError::CONFIG_ENCODING_INVALID;
    }
    const Layout l = layout(encoding);
    const std::size_t expected =
        packet.code == w::code_touchline ? l.touchline_size : l.market_depth_size;
    if (packet.uncompressed_size != expected) {
        return XtsMdError::LENGTH_MISMATCH;
    }
    std::span<const std::uint8_t> m = packet.payload;
    if (packet.deflated) {
        const auto out = scratch.first(std::min(scratch.size(), expected));
        const InflateResult inflated = raw_inflate(packet.payload, out);
        if (inflated.error == InflateError::OUTPUT_LIMIT) {
            return XtsMdError::LENGTH_MISMATCH;  // Longer than its layout.
        }
        if (inflated.error) {
            return XtsMdError::INFLATE_FAILED;
        }
        m = std::span<const std::uint8_t>{out.data(), inflated.size};
    }
    if (m.size() != expected) {
        return XtsMdError::LENGTH_MISMATCH;
    }
    if (read_u16(m, w::message_code_offset) != packet.code ||
        read_i16(m, w::message_segment_offset) != packet.exchange_segment ||
        read_i32(m, w::message_instrument_offset) != packet.instrument_id) {
        return XtsMdError::HEADER_MISMATCH;
    }
    if (read_u16(m, w::message_version_offset) < w::min_message_version) {
        return XtsMdError::VERSION_UNSUPPORTED;
    }
    const std::uint64_t exchange_time = read_u64(m, w::message_exchange_time_offset);
    if (exchange_time >= time_limit) {
        return XtsMdError::TIME_INVALID;
    }

    const auto price_at = [&](std::size_t at) noexcept -> XtsMdPrice {
        return encoding == XtsPriceEncoding::BINARY64
                   ? decode_price_binary64(read_u64(m, at))
                   : decode_price_int32(read_i32(m, at), divisor);
    };
    const auto row_at = [&](std::size_t at) noexcept {
        return XtsMdLevel{price_at(at + w::row_price_offset),
                          d::Quantity{read_i64(m, at + w::row_size_offset)}};
    };

    XtsMdPacket p;
    p.code = packet.code;
    p.exchange_segment = packet.exchange_segment;
    p.instrument_id = packet.instrument_id;
    p.xts_sequence = read_u64(m, w::message_sequence_offset);
    p.exchange_time_seconds = static_cast<std::uint32_t>(exchange_time);
    std::size_t at = w::message_body_offset;
    if (packet.code == w::code_touchline) {
        p.levels = 1;
        p.bids[0] = row_at(at);
        p.asks[0] = row_at(at + l.row_bytes);
        at += 2 * l.row_bytes;
    } else {
        p.levels = w::depth_levels;
        for (auto* side : {&p.bids, &p.asks}) {
            if (read_i32(m, at) != static_cast<std::int32_t>(w::depth_levels)) {
                return XtsMdError::DEPTH_COUNT_INVALID;
            }
            at += w::depth_count_bytes;
            for (std::size_t i = 0; i < w::depth_levels; ++i) {
                (*side)[i] = row_at(at);
                at += l.row_bytes;
            }
        }
        at += 2 * l.row_bytes;  // The touchline rows repeat level one.
    }
    const std::int64_t trade_time = read_i64(m, at + l.trade_time_offset);
    if (trade_time < 0 || static_cast<std::uint64_t>(trade_time) >= time_limit) {
        return XtsMdError::TIME_INVALID;
    }
    p.last_price = price_at(at + l.last_price_offset);
    p.last_quantity = d::Quantity{read_i64(m, at + l.last_quantity_offset)};
    p.cumulative_volume = d::Quantity{read_i64(m, at + l.volume_offset)};
    p.last_trade_time_seconds = static_cast<std::uint32_t>(trade_time);
    return p;
}

// ---------------------------------------------------------------------------
// XtsMarketDataAdapter
// ---------------------------------------------------------------------------

XtsMdResult<XtsMarketDataAdapter> XtsMarketDataAdapter::create(XtsMarketDataConfig config,
                                                               const d::Clock& clock) noexcept
{
    if (!known_encoding(config.encoding)) {
        return XtsMdError::CONFIG_ENCODING_INVALID;
    }
    if (!config.producer.is_valid() || !config.first_contract_id.is_valid() ||
        !config.first_sequence.is_valid()) {
        return XtsMdError::CONFIG_IDENTITY_INVALID;
    }
    if (config.max_staleness.is_negative()) {
        return XtsMdError::CONFIG_STALENESS_INVALID;
    }
    if (config.heartbeat_timeout.nanoseconds() <= 0) {
        return XtsMdError::CONFIG_HEARTBEAT_INVALID;
    }
    if (config.max_frames_per_pump == 0 ||
        config.max_frames_per_pump > max_xts_md_frames_per_pump) {
        return XtsMdError::CONFIG_FRAME_LIMIT_INVALID;
    }
    const std::int64_t offset = config.venue_clock_offset.nanoseconds();
    if (offset > max_xts_md_clock_offset_ns || offset < -max_xts_md_clock_offset_ns) {
        return XtsMdError::CONFIG_CLOCK_OFFSET_INVALID;
    }
    if (config.event_names.empty() || config.event_names.size() > max_xts_md_event_names) {
        return XtsMdError::CONFIG_EVENT_NAMES_INVALID;
    }
    if (config.instruments.empty() || config.instruments.size() > max_xts_md_instruments) {
        return XtsMdError::CONFIG_INSTRUMENTS_INVALID;
    }
    // Building the tables and the adapter may allocate.
    try {
        std::set<std::string_view> names;
        for (const std::string& name : config.event_names) {
            if (name.empty() || name.size() > max_xts_md_event_name_length ||
                !names.insert(name).second) {
                return XtsMdError::CONFIG_EVENT_NAMES_INVALID;
            }
        }
        std::map<VenueKey, d::InstrumentId> table;
        std::set<std::uint64_t> seen;
        std::set<std::int16_t> segments;
        for (const XtsMdInstrumentMapping& m : config.instruments) {
            if (m.exchange_segment != static_cast<std::int16_t>(w::segment_derivatives) ||
                m.instrument_id <= 0 || !m.instrument.is_valid() ||
                !seen.insert(m.instrument.value()).second ||
                !table.emplace(VenueKey{m.exchange_segment, m.instrument_id}, m.instrument)
                     .second) {
                return XtsMdError::CONFIG_INSTRUMENTS_INVALID;
            }
            segments.insert(m.exchange_segment);
        }
        std::map<std::int16_t, std::int32_t> divisors;
        if (config.encoding == XtsPriceEncoding::BINARY64) {
            if (!config.divisors.empty()) {
                return XtsMdError::CONFIG_ENCODING_INVALID;  // A divisor would be ignored.
            }
        } else {
            for (const XtsMdPriceDivisor& v : config.divisors) {
                if (v.divisor <= 0 || !segments.contains(v.exchange_segment) ||
                    !divisors.emplace(v.exchange_segment, v.divisor).second) {
                    return XtsMdError::CONFIG_ENCODING_INVALID;
                }
            }
            if (divisors.size() != segments.size()) {
                return XtsMdError::CONFIG_ENCODING_INVALID;  // A segment has no divisor.
            }
        }
        std::vector<std::uint8_t> scratch(max_message_size, std::uint8_t{0});
        return XtsMarketDataAdapter{std::move(config), clock, std::move(table), std::move(divisors),
                                    std::move(scratch)};
    } catch (...) {
        return XtsMdError::CONFIG_INSTRUMENTS_INVALID;
    }
}

XtsMarketDataAdapter::XtsMarketDataAdapter(XtsMarketDataConfig config, const d::Clock& clock,
                                           std::map<VenueKey, d::InstrumentId> table,
                                           std::map<std::int16_t, std::int32_t> divisors,
                                           std::vector<std::uint8_t> scratch)
    : config_{std::move(config)}, clock_{&clock}, table_{std::move(table)},
      divisors_{std::move(divisors)}, scratch_{std::move(scratch)},
      next_contract_id_{config_.first_contract_id.value()}, next_sequence_{config_.first_sequence}
{
}

MarketDataError XtsMarketDataAdapter::latch(MarketDataError error) noexcept
{
    if (!failure_) {
        failure_ = error;
        if (config_.sink != nullptr) {
            config_.sink->on_gap();
        }
    }
    connected_ = false;
    return error;
}

std::optional<MarketDataError> XtsMarketDataAdapter::observe(d::Timestamp now) noexcept
{
    if (latest_time_ && now < *latest_time_) {
        return latch(MarketDataError::CLOCK_REGRESSION);
    }
    latest_time_ = now;
    return std::nullopt;
}

std::optional<d::ContractHeader>
XtsMarketDataAdapter::next_header(d::Timestamp produced_at) noexcept
{
    if (!next_contract_id_ || !next_sequence_) {
        latch(MarketDataError::IDENTITY_EXHAUSTED);
        return std::nullopt;
    }
    const auto header = d::ContractHeader::create(d::ContractId{*next_contract_id_},
                                                  config_.producer, *next_sequence_, produced_at);
    if (!header.has_value()) {
        latch(MarketDataError::ADAPTER_FAILED);
        return std::nullopt;
    }
    next_contract_id_ = *next_contract_id_ == std::numeric_limits<std::uint64_t>::max()
                            ? std::nullopt
                            : std::optional<std::uint64_t>{*next_contract_id_ + 1u};
    next_sequence_ = next_sequence_->next();
    return header.value();
}

std::optional<MarketDataError>
XtsMarketDataAdapter::apply(const d::MarketEvent& event, d::Timestamp now, bool from_feed) noexcept
{
    if (!known_type(event.type())) {
        return MarketDataError::RECORD_MALFORMED;
    }
    const auto found = instruments_.find(event.instrument().value());
    if (found == instruments_.end()) {
        return MarketDataError::NOT_SUBSCRIBED;
    }
    if (now < event.receive_time()) {
        return MarketDataError::FUTURE_EVENT;
    }
    InstrumentState& s = found->second;
    if (s.last_feed_sequence && !(*s.last_feed_sequence < event.feed_sequence())) {
        s.in_sequence = false;  // Duplicate or out-of-order data (RMS_MARKET_INVALID).
        return MarketDataError::SEQUENCE_REGRESSION;
    }
    if (from_feed && s.awaiting_fresh) {
        // Fresh data after a gap: the feed resumes from this packet.
        s.awaiting_fresh = false;
        s.in_sequence = true;
    } else if (s.awaiting_fresh) {
        s.in_sequence = false;  // Only a packet ends the wait.
    } else {
        s.in_sequence =
            !s.last_feed_sequence || s.last_feed_sequence->next() == event.feed_sequence();
    }
    s.last_feed_sequence = event.feed_sequence();
    if (!s.last_receive_time || *s.last_receive_time < event.receive_time()) {
        s.last_receive_time = event.receive_time();
    }
    PriceSlot& slot = event.type() == d::MarketEventType::TRADE      ? s.trade
                      : event.type() == d::MarketEventType::BEST_BID ? s.bid
                                                                     : s.ask;
    if (event.price() > d::Price::from_units(0) && !event.size().is_negative()) {
        slot.price = event.price();
        slot.invalid = false;
    } else {
        slot.invalid = true;  // Invalid, zero, or negative data (RMS_MARKET_INVALID).
    }
    return std::nullopt;
}

std::optional<MarketDataError> XtsMarketDataAdapter::dispatch(const d::MarketEvent& event,
                                                              d::Timestamp now,
                                                              bool from_feed) noexcept
{
    const auto outcome = apply(event, now, from_feed);
    try {
        hash_record(hasher_, encode_event(event, outcome));
    } catch (...) {
        return latch(MarketDataError::RESOURCE_EXHAUSTED);
    }
    if (outcome) {
        ++events_dropped_;
    } else {
        ++events_applied_;
    }
    return outcome;
}

std::optional<MarketDataError> XtsMarketDataAdapter::subscribe(d::InstrumentId instrument) noexcept
{
    if (failure_) {
        return MarketDataError::ADAPTER_FAILED;
    }
    if (!instrument.is_valid()) {
        return MarketDataError::INVALID_INSTRUMENT;
    }
    if (instruments_.contains(instrument.value())) {
        return MarketDataError::ALREADY_SUBSCRIBED;
    }
    try {
        instruments_.emplace(instrument.value(), InstrumentState{});
    } catch (...) {
        return latch(MarketDataError::RESOURCE_EXHAUSTED);
    }
    return std::nullopt;
}

std::optional<MarketDataError> XtsMarketDataAdapter::on_event(const d::MarketEvent& event) noexcept
{
    if (failure_) {
        return MarketDataError::ADAPTER_FAILED;
    }
    if (const auto error = observe(clock_->now())) {
        return error;
    }
    return dispatch(event, *latest_time_, false);
}

bool XtsMarketDataAdapter::heartbeat_expired(d::Timestamp now) const noexcept
{
    if (!connected_ || !last_alive_) {
        return false;
    }
    const auto silence = now.checked_since(*last_alive_);
    return !silence || *silence > config_.heartbeat_timeout;
}

XtsMdFrameReport XtsMarketDataAdapter::gap(XtsMdError reason, bool open) noexcept
{
    for (auto& entry : instruments_) {
        InstrumentState& s = entry.second;
        s.awaiting_fresh = true;
        s.in_sequence = false;
        s.last_trade.reset();
        s.last_bid.reset();
        s.last_ask.reset();
        s.xts_sequence = {};
    }
    connected_ = open;
    ++gaps_;
    ++fault_counts_[static_cast<std::size_t>(reason)];
    if (config_.sink != nullptr) {
        config_.sink->on_gap();
    }
    XtsMdFrameReport r = report(XtsMdFrameOutcome::GAP);
    r.fault = reason;
    return r;
}

XtsMdFrameReport XtsMarketDataAdapter::dropped(XtsMdError reason) noexcept
{
    ++fault_counts_[static_cast<std::size_t>(reason)];
    XtsMdFrameReport r = report(XtsMdFrameOutcome::DROPPED);
    r.fault = reason;
    return r;
}

XtsMdFrameReport XtsMarketDataAdapter::failed_report() const noexcept
{
    XtsMdFrameReport r = report(XtsMdFrameOutcome::ADAPTER_FAILED);
    r.error = failure_;
    return r;
}

void XtsMarketDataAdapter::drop_packet(XtsMdError reason, XtsMdFrameReport& r) noexcept
{
    ++fault_counts_[static_cast<std::size_t>(reason)];
    ++r.packets_dropped;
    if (!r.fault) {
        r.fault = reason;
    }
}

bool XtsMarketDataAdapter::configured_event(std::string_view name) const noexcept
{
    for (const std::string& configured : config_.event_names) {
        if (configured == name) {
            return true;
        }
    }
    return false;
}

MarketStateResult XtsMarketDataAdapter::snapshot(d::InstrumentId instrument) noexcept
{
    if (failure_) {
        return MarketDataError::ADAPTER_FAILED;
    }
    const d::Timestamp now = clock_->now();
    if (const auto error = observe(now)) {
        return *error;
    }
    if (heartbeat_expired(now)) {
        gap(XtsMdError::HEARTBEAT_TIMEOUT, false);
    }
    if (!instrument.is_valid()) {
        return MarketDataError::INVALID_INSTRUMENT;
    }
    const auto found = instruments_.find(instrument.value());
    if (found == instruments_.end()) {
        return MarketDataError::NOT_SUBSCRIBED;
    }
    const InstrumentState& s = found->second;
    if (!s.last_receive_time) {
        return MarketDataError::NO_DATA;
    }
    // Not negative: every applied receive time is at or before a reading
    // already seen, and readings never decrease.
    const auto age = now.checked_since(*s.last_receive_time);
    if (!age) {
        return MarketDataError::TIME_OVERFLOW;
    }
    const bool stale = *age > config_.max_staleness;
    const bool crossed = s.bid.price && s.ask.price && !(*s.bid.price < *s.ask.price);
    const d::MarketValidity validity{connected_ && !s.awaiting_fresh && s.trade.price.has_value() &&
                                         !s.trade.invalid && !s.bid.invalid && !s.ask.invalid &&
                                         !stale,
                                     s.in_sequence, !crossed};
    const auto header = next_header(now);
    if (!header) {
        return *failure_;
    }
    const auto state =
        d::MarketState::create(*header, instrument, s.trade.price, now, *age, validity);
    if (!state.has_value()) {
        return latch(MarketDataError::ADAPTER_FAILED);
    }
    try {
        hash_record(hasher_, encode_state(state.value()));
        return MarketStateResult{state.value()};
    } catch (...) {
        return latch(MarketDataError::RESOURCE_EXHAUSTED);
    }
}

void XtsMarketDataAdapter::handle_packet(const XtsMdFramedPacket& packet, d::Timestamp now,
                                         XtsMdFrameReport& r) noexcept
{
    if (!decoded_code(packet.code)) {
        ++fault_counts_[static_cast<std::size_t>(XtsMdError::CODE_IGNORED)];
        ++r.packets_ignored;
        return;
    }
    const auto mapped = table_.find(VenueKey{packet.exchange_segment, packet.instrument_id});
    if (mapped == table_.end()) {
        drop_packet(XtsMdError::INSTRUMENT_UNMAPPED, r);
        return;
    }
    std::int32_t divisor = 0;
    if (config_.encoding == XtsPriceEncoding::INT32_DIVISOR) {
        const auto found = divisors_.find(packet.exchange_segment);
        divisor = found == divisors_.end() ? 0 : found->second;
    }
    const auto decoded = decode_packet(packet, config_.encoding, divisor, scratch_);
    if (!decoded.has_value()) {
        drop_packet(decoded.error(), r);
        return;
    }
    const XtsMdPacket& p = decoded.value();
    const d::InstrumentId instrument = mapped->second;
    const auto bid_time = xts_md_venue_time(p.exchange_time_seconds, config_.venue_clock_offset);
    const auto trade_time =
        xts_md_venue_time(p.last_trade_time_seconds, config_.venue_clock_offset);
    if (!bid_time || !trade_time) {
        drop_packet(XtsMdError::TIME_INVALID, r);
        return;
    }

    // State is kept for subscribed instruments only; the events of any other
    // instrument are refused by the port (NOT_SUBSCRIBED).
    const auto found = instruments_.find(instrument.value());
    InstrumentState* s = found == instruments_.end() ? nullptr : &found->second;
    if (s != nullptr) {
        const auto& last = s->xts_sequence[code_slot(p.code)];
        if (last && p.xts_sequence < *last) {
            s->in_sequence = false;  // Never silently ignored (Gate 0 ruling 3).
            drop_packet(XtsMdError::XTS_SEQUENCE_REGRESSION, r);
            return;
        }
        s->xts_sequence[code_slot(p.code)] = p.xts_sequence;
    }

    // Change-only emission (Gate 0 ruling 2).
    const QuoteMemory bid{p.bids[0].price, p.bids[0].size, p.exchange_time_seconds};
    const QuoteMemory ask{p.asks[0].price, p.asks[0].size, p.exchange_time_seconds};
    const auto quote_changes = [this](const std::optional<QuoteMemory>& last,
                                      const QuoteMemory& next) noexcept {
        if (!last) {
            return true;
        }
        if (last->price == next.price && last->size == next.size) {
            return false;
        }
        if (next.exchange_time_seconds < last->exchange_time_seconds) {
            ++stale_suppressed_;  // A late packet never reverts the book.
            return false;
        }
        return true;
    };
    const bool emit_trade = s == nullptr || !s->last_trade ||
                            p.cumulative_volume.value() > s->last_trade->cumulative_volume ||
                            (p.cumulative_volume.value() == s->last_trade->cumulative_volume &&
                             p.last_trade_time_seconds > s->last_trade->trade_time_seconds);
    const bool emit_bid = s == nullptr || quote_changes(s->last_bid, bid);
    const bool emit_ask = s == nullptr || quote_changes(s->last_ask, ask);

    struct Observation {
        bool emit;
        d::MarketEventType type;
        XtsMdPrice price;
        d::Quantity size;
        d::Timestamp exchange_time;
    };
    const std::array<Observation, 3> observations{{
        {emit_trade, d::MarketEventType::TRADE, p.last_price, p.last_quantity, *trade_time},
        {emit_bid, d::MarketEventType::BEST_BID, bid.price, bid.size, *bid_time},
        {emit_ask, d::MarketEventType::BEST_ASK, ask.price, ask.size, *bid_time},
    }};
    if (!emit_trade && !emit_bid && !emit_ask) {
        ++r.packets_unchanged;
        // Only a subscribed instrument has state, so only it can be unchanged.
        if (config_.sink != nullptr) {
            config_.sink->on_unchanged(instrument, now);
        }
        return;
    }

    // The instrument's next feed sequence (the venue's cannot serve).
    std::optional<d::SequenceNumber> feed_sequence{d::SequenceNumber{1}};
    if (s != nullptr && s->last_feed_sequence) {
        feed_sequence = s->last_feed_sequence->next();
    }
    std::uint32_t applied = 0;
    for (const Observation& o : observations) {
        if (!o.emit) {
            continue;
        }
        if (!feed_sequence) {
            latch(MarketDataError::IDENTITY_EXHAUSTED);
            return;
        }
        const auto header = next_header(now);
        if (!header) {
            return;
        }
        // An invalid price is carried as zero so the slot is flagged invalid.
        const d::Price price = o.price.value_or(d::Price::from_units(0));
        const auto event = d::MarketEvent::create(*header, instrument, o.type, price, o.size,
                                                  o.exchange_time, now, *feed_sequence);
        if (!event.has_value()) {
            latch(MarketDataError::ADAPTER_FAILED);
            return;
        }
        const auto outcome = dispatch(event.value(), now, true);
        if (failure_) {
            return;
        }
        if (outcome) {
            ++r.events_dropped;
            if (!r.error) {
                r.error = outcome;
            }
            continue;
        }
        ++r.events_applied;
        ++applied;
        feed_sequence = feed_sequence->next();
        if (config_.sink != nullptr) {
            config_.sink->on_applied(event.value());
        }
        // Applied, so the instrument is subscribed and `s` is set.
        if (s != nullptr) {
            if (o.type == d::MarketEventType::TRADE) {
                s->last_trade = TradeMemory{p.cumulative_volume.value(), p.last_trade_time_seconds};
            } else if (o.type == d::MarketEventType::BEST_BID) {
                s->last_bid = bid;
            } else {
                s->last_ask = ask;
            }
        }
    }
    if (applied == 0) {
        drop_packet(XtsMdError::EVENT_REFUSED, r);
    } else {
        ++r.packets_applied;
    }
}

XtsMdFrameReport XtsMarketDataAdapter::handle_event(const SocketIoFrame& frame,
                                                    d::Timestamp now) noexcept
{
    if (!configured_event(frame.event_name)) {
        return dropped(XtsMdError::EVENT_UNKNOWN);
    }
    if (frame.attachments.empty()) {
        return dropped(XtsMdError::ATTACHMENT_MISSING);
    }
    XtsMdFrameReport r = report(XtsMdFrameOutcome::NO_EVENT);
    for (const std::vector<std::uint8_t>& attachment : frame.attachments) {
        std::span<const std::uint8_t> rest{attachment};
        if (rest.empty()) {
            drop_packet(XtsMdError::PACKET_TOO_SHORT, r);
        }
        while (!rest.empty()) {
            const auto framed = next_packet(rest);
            if (!framed.has_value()) {
                // The rest of the attachment cannot be framed.
                drop_packet(framed.error(), r);
                break;
            }
            handle_packet(framed.value(), now, r);
            if (failure_) {
                return failed_report();
            }
            rest = rest.subspan(framed.value().size);
        }
    }
    if (r.events_applied > 0) {
        r.outcome = XtsMdFrameOutcome::APPLIED;
    } else if (r.packets_dropped > 0) {
        r.outcome = XtsMdFrameOutcome::DROPPED;
    }
    return r;
}

XtsMdFrameReport XtsMarketDataAdapter::handle(const SocketIoFrame& frame, d::Timestamp now) noexcept
{
    if (heartbeat_expired(now)) {
        // The silence before this frame already broke the stream; the frame
        // itself is not applied, except that a CONNECTED frame opens a new
        // connection.
        const bool opens = frame.kind == SocketIoFrameKind::CONNECTED;
        if (opens) {
            last_alive_ = now;
        }
        return gap(XtsMdError::HEARTBEAT_TIMEOUT, opens);
    }
    switch (frame.kind) {
    case SocketIoFrameKind::CONNECTED:
        last_alive_ = now;
        if (connected_) {
            return gap(XtsMdError::RECONNECTED, true);
        }
        connected_ = true;
        return report(XtsMdFrameOutcome::NO_EVENT);
    case SocketIoFrameKind::HEARTBEAT:
        if (!connected_) {
            return dropped(XtsMdError::NOT_CONNECTED);
        }
        last_alive_ = now;
        return report(XtsMdFrameOutcome::NO_EVENT);
    case SocketIoFrameKind::DISCONNECTED:
        return gap(XtsMdError::DISCONNECTED, false);
    case SocketIoFrameKind::EVENT:
        if (!connected_) {
            return dropped(XtsMdError::NOT_CONNECTED);
        }
        last_alive_ = now;
        return handle_event(frame, now);
    }
    return gap(XtsMdError::FRAME_KIND_INVALID, false);
}

XtsMdFrameReport XtsMarketDataAdapter::translate_frame(const SocketIoFrame& frame) noexcept
{
    if (failure_) {
        return failed_report();
    }
    const d::Timestamp now = clock_->now();
    if (observe(now)) {
        return failed_report();
    }
    return handle(frame, now);
}

XtsMdFrameReport XtsMarketDataAdapter::check_liveness() noexcept
{
    if (failure_) {
        return failed_report();
    }
    const d::Timestamp now = clock_->now();
    if (observe(now)) {
        return failed_report();
    }
    if (heartbeat_expired(now)) {
        return gap(XtsMdError::HEARTBEAT_TIMEOUT, false);
    }
    if (!connected_) {
        return dropped(XtsMdError::NOT_CONNECTED);
    }
    return report(XtsMdFrameOutcome::NO_EVENT);
}

XtsMdPumpResult XtsMarketDataAdapter::pump(SocketIoTransportPort& transport) noexcept
{
    if (failure_) {
        return MarketDataError::ADAPTER_FAILED;
    }
    const d::Timestamp now = clock_->now();
    if (const auto error = observe(now)) {
        return *error;
    }
    XtsMdPumpReport totals{0, 0, 0, 0, 0, 0, 0, 0, 0};
    while (totals.frames < config_.max_frames_per_pump) {
        const auto frame = transport.poll();
        if (!frame) {
            break;
        }
        ++totals.frames;
        const XtsMdFrameReport r = handle(*frame, now);
        if (failure_) {
            return *failure_;
        }
        totals.packets_applied += r.packets_applied;
        totals.packets_unchanged += r.packets_unchanged;
        totals.packets_ignored += r.packets_ignored;
        totals.packets_dropped += r.packets_dropped;
        totals.events_applied += r.events_applied;
        totals.events_dropped += r.events_dropped;
        if (r.outcome == XtsMdFrameOutcome::DROPPED) {
            ++totals.frames_dropped;
        } else if (r.outcome == XtsMdFrameOutcome::GAP) {
            ++totals.gaps;
        }
    }
    return totals;
}

std::optional<d::Sha256Digest> XtsMarketDataAdapter::digest() const noexcept
{
    audit::Sha256 hasher = hasher_;
    return hasher.finish();
}

bool XtsMarketDataAdapter::awaiting_fresh_data(d::InstrumentId instrument) const noexcept
{
    const auto found = instruments_.find(instrument.value());
    return found != instruments_.end() && found->second.awaiting_fresh;
}

}  // namespace trading_platform::adapters
