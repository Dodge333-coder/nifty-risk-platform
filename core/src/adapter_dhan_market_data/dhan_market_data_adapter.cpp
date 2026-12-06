// Offline DhanHQ v2 market-data feed adapter (TPLAT-063). See
// include/trading_platform/adapters/dhan_market_data_adapter.hpp for the rules.

#include <trading_platform/adapters/dhan_feed_transport_port.hpp>
#include <trading_platform/adapters/dhan_market_data_adapter.hpp>
#include <trading_platform/audit/sha256.hpp>
#include <trading_platform/domain/contracts.hpp>
#include <trading_platform/domain/primitives.hpp>
#include <trading_platform/market_data/market_data_port.hpp>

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
#include <utility>
#include <vector>

namespace trading_platform::adapters {

namespace d = domain;
namespace w = dhan_feed_wire;
using market_data::MarketDataError;
using market_data::MarketStateResult;

// Prices are IEEE 754 binary32 on the wire; the exact conversion needs binary64.
static_assert(std::numeric_limits<float>::is_iec559 && sizeof(float) == 4);
static_assert(std::numeric_limits<double>::is_iec559);

namespace {

// ---------------------------------------------------------------------------
// Little-endian reads (the caller has checked the packet size)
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

// Two's-complement reinterpretation (modular conversion, well defined in C++20).
std::int16_t read_i16(std::span<const std::uint8_t> b, std::size_t at) noexcept
{
    return static_cast<std::int16_t>(read_u16(b, at));
}

std::int32_t read_i32(std::span<const std::uint8_t> b, std::size_t at) noexcept
{
    return static_cast<std::int32_t>(read_u32(b, at));
}

std::optional<std::size_t> packet_size(std::uint8_t code) noexcept
{
    switch (code) {
    case w::code_ticker:
        return w::ticker_size;
    case w::code_quote:
        return w::quote_size;
    case w::code_full:
        return w::full_size;
    case w::code_disconnect:
        return w::disconnect_size;
    default:
        return std::nullopt;
    }
}

DhanPacketKind packet_kind(std::uint8_t code) noexcept
{
    switch (code) {
    case w::code_ticker:
        return DhanPacketKind::TICKER;
    case w::code_quote:
        return DhanPacketKind::QUOTE;
    case w::code_full:
        return DhanPacketKind::FULL;
    default:
        return DhanPacketKind::DISCONNECT;
    }
}

bool kind_matches(DhanPacketKind kind, DhanFeedMode mode) noexcept
{
    switch (mode) {
    case DhanFeedMode::TICKER:
        return kind == DhanPacketKind::TICKER;
    case DhanFeedMode::QUOTE:
        return kind == DhanPacketKind::QUOTE;
    case DhanFeedMode::FULL:
        return kind == DhanPacketKind::FULL;
    }
    return false;
}

bool known_mode(DhanFeedMode mode) noexcept
{
    switch (mode) {
    case DhanFeedMode::TICKER:
    case DhanFeedMode::QUOTE:
    case DhanFeedMode::FULL:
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

DhanFrameReport report(DhanFrameOutcome outcome) noexcept
{
    return DhanFrameReport{outcome, 0, 0, std::nullopt, std::nullopt};
}

}  // namespace

// ---------------------------------------------------------------------------
// Decoding
// ---------------------------------------------------------------------------

DhanPrice decode_price(std::uint32_t binary32_bits) noexcept
{
    // Widening binary32 to binary64 is exact, and so is the product: a
    // 24-bit significand times 10000 (14 bits) fits in 53 bits. modf is exact.
    // No step depends on the rounding mode.
    const double value = static_cast<double>(std::bit_cast<float>(binary32_bits));
    if (!std::isfinite(value) || !(value > 0.0)) {
        return std::nullopt;
    }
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

DhanResult<DhanPacket> decode_packet(std::span<const std::uint8_t> bytes) noexcept
{
    if (bytes.size() < w::header_size) {
        return DhanFeedError::PACKET_TOO_SHORT;
    }
    const std::uint8_t code = bytes[w::header_code_offset];
    const auto expected = packet_size(code);
    if (!expected) {
        return DhanFeedError::CODE_UNKNOWN;
    }
    const std::int16_t length = read_i16(bytes, w::header_length_offset);
    if (length < 0 || static_cast<std::size_t>(length) != bytes.size() ||
        bytes.size() != *expected) {
        return DhanFeedError::LENGTH_MISMATCH;
    }
    DhanPacket p{packet_kind(code),
                 bytes[w::header_segment_offset],
                 read_i32(bytes, w::header_security_offset),
                 std::nullopt,
                 d::Quantity{0},
                 0,
                 std::nullopt,
                 d::Quantity{0},
                 std::nullopt,
                 d::Quantity{0},
                 0};
    switch (p.kind) {
    case DhanPacketKind::DISCONNECT:
        p.disconnect_reason = read_i16(bytes, w::disconnect_reason_offset);
        return p;
    case DhanPacketKind::TICKER:
        p.last_price = decode_price(read_u32(bytes, w::last_price_offset));
        p.trade_time_seconds = read_i32(bytes, w::ticker_trade_time_offset);
        return p;
    case DhanPacketKind::QUOTE:
    case DhanPacketKind::FULL:
        break;
    }
    p.last_price = decode_price(read_u32(bytes, w::last_price_offset));
    p.last_quantity = d::Quantity{read_i16(bytes, w::last_quantity_offset)};
    p.trade_time_seconds = read_i32(bytes, w::trade_time_offset);
    if (p.kind == DhanPacketKind::FULL) {
        p.best_bid_quantity =
            d::Quantity{read_i32(bytes, w::depth_offset + w::depth_bid_quantity_offset)};
        p.best_ask_quantity =
            d::Quantity{read_i32(bytes, w::depth_offset + w::depth_ask_quantity_offset)};
        p.best_bid = decode_price(read_u32(bytes, w::depth_offset + w::depth_bid_price_offset));
        p.best_ask = decode_price(read_u32(bytes, w::depth_offset + w::depth_ask_price_offset));
    }
    return p;
}

// ---------------------------------------------------------------------------
// DhanMarketDataAdapter
// ---------------------------------------------------------------------------

DhanResult<DhanMarketDataAdapter> DhanMarketDataAdapter::create(DhanMarketDataConfig config,
                                                                const d::Clock& clock) noexcept
{
    if (!known_mode(config.mode)) {
        return DhanFeedError::CONFIG_MODE_INVALID;
    }
    if (!config.producer.is_valid() || !config.first_contract_id.is_valid() ||
        !config.first_sequence.is_valid()) {
        return DhanFeedError::CONFIG_IDENTITY_INVALID;
    }
    if (config.max_staleness.is_negative()) {
        return DhanFeedError::CONFIG_STALENESS_INVALID;
    }
    if (config.heartbeat_timeout.nanoseconds() <= 0) {
        return DhanFeedError::CONFIG_HEARTBEAT_INVALID;
    }
    if (config.max_frames_per_pump == 0 || config.max_frames_per_pump > max_dhan_frames_per_pump) {
        return DhanFeedError::CONFIG_FRAME_LIMIT_INVALID;
    }
    if (config.instruments.empty() || config.instruments.size() > max_dhan_instruments) {
        return DhanFeedError::CONFIG_INSTRUMENTS_INVALID;
    }
    // Building the table and the adapter may allocate.
    try {
        std::map<VenueKey, d::InstrumentId> table;
        std::set<std::uint64_t> seen;
        for (const DhanInstrumentMapping& m : config.instruments) {
            if (m.security_id <= 0 || !m.instrument.is_valid() ||
                !seen.insert(m.instrument.value()).second ||
                !table.emplace(VenueKey{m.exchange_segment, m.security_id}, m.instrument).second) {
                return DhanFeedError::CONFIG_INSTRUMENTS_INVALID;
            }
        }
        return DhanMarketDataAdapter{std::move(config), clock, std::move(table)};
    } catch (...) {
        return DhanFeedError::CONFIG_INSTRUMENTS_INVALID;
    }
}

DhanMarketDataAdapter::DhanMarketDataAdapter(DhanMarketDataConfig config, const d::Clock& clock,
                                             std::map<VenueKey, d::InstrumentId> table)
    : config_{std::move(config)}, clock_{&clock}, table_{std::move(table)},
      next_contract_id_{config_.first_contract_id.value()}, next_sequence_{config_.first_sequence}
{
}

MarketDataError DhanMarketDataAdapter::latch(MarketDataError error) noexcept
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

std::optional<MarketDataError> DhanMarketDataAdapter::observe(d::Timestamp now) noexcept
{
    if (latest_time_ && now < *latest_time_) {
        return latch(MarketDataError::CLOCK_REGRESSION);
    }
    latest_time_ = now;
    return std::nullopt;
}

std::optional<d::ContractHeader>
DhanMarketDataAdapter::next_header(d::Timestamp produced_at) noexcept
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
DhanMarketDataAdapter::apply(const d::MarketEvent& event, d::Timestamp now, bool from_feed) noexcept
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

std::optional<MarketDataError> DhanMarketDataAdapter::dispatch(const d::MarketEvent& event,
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

std::optional<MarketDataError> DhanMarketDataAdapter::subscribe(d::InstrumentId instrument) noexcept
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

std::optional<MarketDataError> DhanMarketDataAdapter::on_event(const d::MarketEvent& event) noexcept
{
    if (failure_) {
        return MarketDataError::ADAPTER_FAILED;
    }
    if (const auto error = observe(clock_->now())) {
        return error;
    }
    return dispatch(event, *latest_time_, false);
}

bool DhanMarketDataAdapter::heartbeat_expired(d::Timestamp now) const noexcept
{
    if (!connected_ || !last_alive_) {
        return false;
    }
    const auto silence = now.checked_since(*last_alive_);
    return !silence || *silence > config_.heartbeat_timeout;
}

DhanFrameReport DhanMarketDataAdapter::gap(DhanFeedError reason, bool open) noexcept
{
    for (auto& entry : instruments_) {
        entry.second.awaiting_fresh = true;
        entry.second.in_sequence = false;
    }
    connected_ = open;
    ++gaps_;
    ++fault_counts_[static_cast<std::size_t>(reason)];
    if (config_.sink != nullptr) {
        config_.sink->on_gap();
    }
    DhanFrameReport r = report(DhanFrameOutcome::GAP);
    r.fault = reason;
    return r;
}

DhanFrameReport DhanMarketDataAdapter::dropped(DhanFeedError reason) noexcept
{
    ++fault_counts_[static_cast<std::size_t>(reason)];
    DhanFrameReport r = report(DhanFrameOutcome::DROPPED);
    r.fault = reason;
    return r;
}

DhanFrameReport DhanMarketDataAdapter::failed_report() const noexcept
{
    DhanFrameReport r = report(DhanFrameOutcome::ADAPTER_FAILED);
    r.error = failure_;
    return r;
}

MarketStateResult DhanMarketDataAdapter::snapshot(d::InstrumentId instrument) noexcept
{
    if (failure_) {
        return MarketDataError::ADAPTER_FAILED;
    }
    const d::Timestamp now = clock_->now();
    if (const auto error = observe(now)) {
        return *error;
    }
    if (heartbeat_expired(now)) {
        gap(DhanFeedError::HEARTBEAT_TIMEOUT, false);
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

std::optional<DhanFeedSubscription> DhanMarketDataAdapter::subscription() const noexcept
{
    try {
        DhanFeedSubscription s{config_.mode, {}};
        s.instruments.reserve(config_.instruments.size());
        for (const DhanInstrumentMapping& m : config_.instruments) {
            s.instruments.push_back(DhanFeedInstrument{m.exchange_segment, m.security_id});
        }
        return s;
    } catch (...) {
        return std::nullopt;
    }
}

DhanFrameReport DhanMarketDataAdapter::handle_packet(std::span<const std::uint8_t> bytes,
                                                     d::Timestamp now) noexcept
{
    const auto decoded = decode_packet(bytes);
    if (!decoded.has_value()) {
        return dropped(decoded.error());
    }
    const DhanPacket& p = decoded.value();
    if (p.kind == DhanPacketKind::DISCONNECT) {
        return gap(DhanFeedError::VENUE_DISCONNECT, false);
    }
    if (!kind_matches(p.kind, config_.mode)) {
        return dropped(DhanFeedError::MODE_MISMATCH);
    }
    const auto mapped = table_.find(VenueKey{p.exchange_segment, p.security_id});
    if (mapped == table_.end()) {
        return dropped(DhanFeedError::SECURITY_UNMAPPED);
    }
    const d::InstrumentId instrument = mapped->second;
    // i32 seconds times 10^9 always fits in i64.
    const d::Timestamp exchange_time{static_cast<std::int64_t>(p.trade_time_seconds) *
                                     1'000'000'000};

    struct Observation {
        d::MarketEventType type;
        DhanPrice price;
        d::Quantity size;
    };
    std::array<Observation, 3> observations{{
        {d::MarketEventType::TRADE, p.last_price, p.last_quantity},
        {d::MarketEventType::BEST_BID, p.best_bid, p.best_bid_quantity},
        {d::MarketEventType::BEST_ASK, p.best_ask, p.best_ask_quantity},
    }};
    const std::size_t emitted = p.kind == DhanPacketKind::FULL ? 3u : 1u;

    // The instrument's next feed sequence (the venue sends none).
    const auto state = instruments_.find(instrument.value());
    std::optional<d::SequenceNumber> feed_sequence{d::SequenceNumber{1}};
    if (state != instruments_.end() && state->second.last_feed_sequence) {
        feed_sequence = state->second.last_feed_sequence->next();
    }

    DhanFrameReport r = report(DhanFrameOutcome::APPLIED);
    for (std::size_t i = 0; i < emitted; ++i) {
        if (!feed_sequence) {
            latch(MarketDataError::IDENTITY_EXHAUSTED);
            return failed_report();
        }
        const auto header = next_header(now);
        if (!header) {
            return failed_report();
        }
        // An invalid price is carried as zero so the slot is flagged invalid.
        const d::Price price = observations[i].price.value_or(d::Price::from_units(0));
        const auto event =
            d::MarketEvent::create(*header, instrument, observations[i].type, price,
                                   observations[i].size, exchange_time, now, *feed_sequence);
        if (!event.has_value()) {
            latch(MarketDataError::ADAPTER_FAILED);
            return failed_report();
        }
        const auto outcome = dispatch(event.value(), now, true);
        if (failure_) {
            return failed_report();
        }
        if (outcome) {
            ++r.events_dropped;
            if (!r.error) {
                r.error = outcome;
            }
        } else {
            ++r.events_applied;
            feed_sequence = feed_sequence->next();
            if (config_.sink != nullptr) {
                config_.sink->on_applied(event.value());
            }
        }
    }
    if (r.events_applied == 0) {
        r.outcome = DhanFrameOutcome::DROPPED;
        r.fault = DhanFeedError::EVENT_REFUSED;
        ++fault_counts_[static_cast<std::size_t>(DhanFeedError::EVENT_REFUSED)];
    }
    return r;
}

DhanFrameReport DhanMarketDataAdapter::handle(const DhanFeedFrame& frame, d::Timestamp now) noexcept
{
    if (heartbeat_expired(now)) {
        // The silence before this frame already broke the stream; the frame
        // itself is not applied, except that a CONNECTED frame opens a new
        // connection.
        const bool opens = frame.kind == DhanFeedFrameKind::CONNECTED;
        if (opens) {
            last_alive_ = now;
        }
        return gap(DhanFeedError::HEARTBEAT_TIMEOUT, opens);
    }
    switch (frame.kind) {
    case DhanFeedFrameKind::CONNECTED:
        last_alive_ = now;
        if (connected_) {
            return gap(DhanFeedError::RECONNECTED, true);
        }
        connected_ = true;
        return report(DhanFrameOutcome::NO_EVENT);
    case DhanFeedFrameKind::HEARTBEAT:
        if (!connected_) {
            return dropped(DhanFeedError::NOT_CONNECTED);
        }
        last_alive_ = now;
        return report(DhanFrameOutcome::NO_EVENT);
    case DhanFeedFrameKind::DISCONNECTED:
        return gap(DhanFeedError::DISCONNECTED, false);
    case DhanFeedFrameKind::PACKET:
        if (!connected_) {
            return dropped(DhanFeedError::NOT_CONNECTED);
        }
        last_alive_ = now;
        return handle_packet(frame.payload, now);
    }
    return gap(DhanFeedError::FRAME_KIND_INVALID, false);
}

DhanFrameReport DhanMarketDataAdapter::translate_frame(const DhanFeedFrame& frame) noexcept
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

DhanFrameReport DhanMarketDataAdapter::check_liveness() noexcept
{
    if (failure_) {
        return failed_report();
    }
    const d::Timestamp now = clock_->now();
    if (observe(now)) {
        return failed_report();
    }
    if (heartbeat_expired(now)) {
        return gap(DhanFeedError::HEARTBEAT_TIMEOUT, false);
    }
    if (!connected_) {
        return dropped(DhanFeedError::NOT_CONNECTED);
    }
    return report(DhanFrameOutcome::NO_EVENT);
}

DhanPumpResult DhanMarketDataAdapter::pump(DhanFeedTransportPort& transport) noexcept
{
    if (failure_) {
        return MarketDataError::ADAPTER_FAILED;
    }
    const d::Timestamp now = clock_->now();
    if (const auto error = observe(now)) {
        return *error;
    }
    DhanPumpReport totals{0, 0, 0, 0, 0};
    while (totals.frames < config_.max_frames_per_pump) {
        const auto frame = transport.poll();
        if (!frame) {
            break;
        }
        ++totals.frames;
        const DhanFrameReport r = handle(*frame, now);
        if (failure_) {
            return *failure_;
        }
        totals.events_applied += r.events_applied;
        totals.events_dropped += r.events_dropped;
        if (r.outcome == DhanFrameOutcome::DROPPED) {
            ++totals.frames_dropped;
        } else if (r.outcome == DhanFrameOutcome::GAP) {
            ++totals.gaps;
        }
    }
    return totals;
}

std::optional<d::Sha256Digest> DhanMarketDataAdapter::digest() const noexcept
{
    audit::Sha256 hasher = hasher_;
    return hasher.finish();
}

bool DhanMarketDataAdapter::awaiting_fresh_data(d::InstrumentId instrument) const noexcept
{
    const auto found = instruments_.find(instrument.value());
    return found != instruments_.end() && found->second.awaiting_fresh;
}

}  // namespace trading_platform::adapters
