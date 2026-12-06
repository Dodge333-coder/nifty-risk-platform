// Recorded synthetic market-data source (TPLAT-032). See
// include/trading_platform/adapters/recorded_market_data.hpp for the rules.

#include <trading_platform/adapters/recorded_market_data.hpp>
#include <trading_platform/audit/sha256.hpp>
#include <trading_platform/domain/contracts.hpp>
#include <trading_platform/domain/primitives.hpp>
#include <trading_platform/market_data/market_data_port.hpp>

#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <span>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace trading_platform::adapters {

namespace d = domain;
using market_data::MarketDataError;
using market_data::MarketStateResult;

namespace {

// ---------------------------------------------------------------------------
// Encoding helpers
// ---------------------------------------------------------------------------

void put_u8(std::vector<std::uint8_t>& out, std::uint8_t v) { out.push_back(v); }

void put_u64(std::vector<std::uint8_t>& out, std::uint64_t v)
{
    for (int i = 0; i < 8; ++i) {
        out.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
    }
}

void put_i64(std::vector<std::uint8_t>& out, std::int64_t v)
{
    // Two's-complement bit pattern (modular conversion, well defined in C++20).
    put_u64(out, static_cast<std::uint64_t>(v));
}

void put_header(std::vector<std::uint8_t>& out, const d::ContractHeader& header)
{
    put_u64(out, header.id().value());
    put_u64(out, header.producer().value());
    put_u64(out, header.sequence().value());
    put_i64(out, header.produced_at().nanoseconds_since_epoch());
}

// Adds one length-prefixed record to a running digest.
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
// Recording text
// ---------------------------------------------------------------------------

// Whole-field decimal parse; from_chars accepts no '+', space, or prefix.
template <typename Int> std::optional<Int> parse_integer(std::string_view text) noexcept
{
    if (text.empty()) {
        return std::nullopt;
    }
    Int value{};
    const char* const end = text.data() + text.size();
    const auto [ptr, ec] = std::from_chars(text.data(), end, value);
    if (ec != std::errc{} || ptr != end) {
        return std::nullopt;
    }
    return value;
}

std::optional<d::MarketEventType> parse_type(std::string_view text) noexcept
{
    if (text == "TRADE") {
        return d::MarketEventType::TRADE;
    }
    if (text == "BEST_BID") {
        return d::MarketEventType::BEST_BID;
    }
    if (text == "BEST_ASK") {
        return d::MarketEventType::BEST_ASK;
    }
    return std::nullopt;
}

constexpr std::size_t recording_fields = 7;

std::optional<RecordedTick> parse_line(std::string_view line) noexcept
{
    std::array<std::string_view, recording_fields> fields{};
    std::size_t count = 0;
    while (true) {
        const std::size_t comma = line.find(',');
        if (count == fields.size()) {
            return std::nullopt;  // Too many fields.
        }
        fields[count++] = line.substr(0, comma);
        if (comma == std::string_view::npos) {
            break;
        }
        line.remove_prefix(comma + 1);
    }
    if (count != fields.size()) {
        return std::nullopt;
    }
    const auto sequence = parse_integer<std::uint64_t>(fields[0]);
    const auto instrument = parse_integer<std::uint64_t>(fields[1]);
    const auto type = parse_type(fields[2]);
    const auto price = d::Price::parse(fields[3]);
    const auto size = parse_integer<std::int64_t>(fields[4]);
    const auto exchange_ns = parse_integer<std::int64_t>(fields[5]);
    const auto receive_ns = parse_integer<std::int64_t>(fields[6]);
    if (!sequence || *sequence == 0u || !instrument || *instrument == 0u || !type || !price ||
        !size || !exchange_ns || !receive_ns) {
        return std::nullopt;
    }
    return RecordedTick{d::InstrumentId{*instrument},
                        *type,
                        *price,
                        d::Quantity{*size},
                        d::Timestamp{*exchange_ns},
                        d::Timestamp{*receive_ns},
                        d::SequenceNumber{*sequence}};
}

}  // namespace

ParsedRecording parse_recording(std::string_view text)
{
    std::vector<RecordedTick> ticks;
    std::size_t number = 0;
    while (!text.empty()) {
        ++number;
        const std::size_t newline = text.find('\n');
        const std::string_view line = text.substr(0, newline);
        text.remove_prefix(newline == std::string_view::npos ? text.size() : newline + 1);
        if (line.find('\r') != std::string_view::npos) {
            return ParsedRecording::failure(number);
        }
        if (line.empty() || line.front() == '#') {
            continue;
        }
        const auto tick = parse_line(line);
        if (!tick) {
            return ParsedRecording::failure(number);
        }
        ticks.push_back(*tick);
    }
    return ParsedRecording{std::move(ticks)};
}

// ---------------------------------------------------------------------------
// Encodings
// ---------------------------------------------------------------------------

std::vector<std::uint8_t> encode_market_event(const d::MarketEvent& event,
                                              std::optional<MarketDataError> outcome)
{
    std::vector<std::uint8_t> out;
    out.reserve(96);
    put_u8(out, market_event_record_tag);
    put_u8(out, market_data_encoding_version);
    put_header(out, event.header());
    put_u64(out, event.instrument().value());
    put_u8(out, static_cast<std::uint8_t>(event.type()));
    put_i64(out, event.price().units());
    put_i64(out, event.size().value());
    put_i64(out, event.exchange_time().nanoseconds_since_epoch());
    put_i64(out, event.receive_time().nanoseconds_since_epoch());
    put_u64(out, event.feed_sequence().value());
    // Error values are below 255, so 1 + value fits in a byte.
    put_u8(out, outcome ? static_cast<std::uint8_t>(1u + static_cast<unsigned>(*outcome))
                        : std::uint8_t{0});
    return out;
}

std::vector<std::uint8_t> encode_market_state(const d::MarketState& state)
{
    std::vector<std::uint8_t> out;
    out.reserve(80);
    put_u8(out, market_state_record_tag);
    put_u8(out, market_data_encoding_version);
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

// ---------------------------------------------------------------------------
// RecordedMarketDataAdapter
// ---------------------------------------------------------------------------

std::optional<RecordedMarketDataAdapter>
RecordedMarketDataAdapter::create(const d::Clock& clock, RecordedMarketDataIdentity identity,
                                  d::Duration max_staleness) noexcept
{
    if (!identity.producer.is_valid() || !identity.first_contract_id.is_valid() ||
        !identity.first_sequence.is_valid() || max_staleness.is_negative()) {
        return std::nullopt;
    }
    // Constructing and moving the containers may allocate (MSVC node containers).
    try {
        return RecordedMarketDataAdapter{clock, identity, max_staleness};
    } catch (...) {
        return std::nullopt;
    }
}

RecordedMarketDataAdapter::RecordedMarketDataAdapter(const d::Clock& clock,
                                                     RecordedMarketDataIdentity identity,
                                                     d::Duration max_staleness) noexcept
    : clock_{&clock}, producer_{identity.producer}, max_staleness_{max_staleness},
      next_contract_id_{identity.first_contract_id.value()}, next_sequence_{identity.first_sequence}
{
}

MarketDataError RecordedMarketDataAdapter::latch(MarketDataError error) noexcept
{
    if (!failure_) {
        failure_ = error;
    }
    return error;
}

std::optional<MarketDataError> RecordedMarketDataAdapter::observe(d::Timestamp now) noexcept
{
    if (latest_time_ && now < *latest_time_) {
        return latch(MarketDataError::CLOCK_REGRESSION);
    }
    latest_time_ = now;
    return std::nullopt;
}

std::optional<d::ContractHeader>
RecordedMarketDataAdapter::next_header(d::Timestamp produced_at) noexcept
{
    if (!next_contract_id_ || !next_sequence_) {
        latch(MarketDataError::IDENTITY_EXHAUSTED);
        return std::nullopt;
    }
    const auto header = d::ContractHeader::create(d::ContractId{*next_contract_id_}, producer_,
                                                  *next_sequence_, produced_at);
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

std::optional<MarketDataError> RecordedMarketDataAdapter::apply(const d::MarketEvent& event,
                                                                d::Timestamp now) noexcept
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
    s.in_sequence = !s.last_feed_sequence || s.last_feed_sequence->next() == event.feed_sequence();
    s.last_feed_sequence = event.feed_sequence();
    if (!s.last_receive_time || *s.last_receive_time < event.receive_time()) {
        s.last_receive_time = event.receive_time();
    }
    PriceSlot& slot = event.type() == d::MarketEventType::TRADE      ? s.trade
                      : event.type() == d::MarketEventType::BEST_BID ? s.bid
                                                                     : s.ask;
    if (event.price() > d::Price::from_units(0) && event.size().is_positive()) {
        slot.price = event.price();
        slot.invalid = false;
    } else {
        slot.invalid = true;  // Zero or negative data (RMS_MARKET_INVALID).
    }
    return std::nullopt;
}

std::optional<MarketDataError> RecordedMarketDataAdapter::dispatch(const d::MarketEvent& event,
                                                                   d::Timestamp now) noexcept
{
    const auto outcome = apply(event, now);
    try {
        hash_record(hasher_, encode_market_event(event, outcome));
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

std::optional<MarketDataError>
RecordedMarketDataAdapter::subscribe(d::InstrumentId instrument) noexcept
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

std::optional<MarketDataError>
RecordedMarketDataAdapter::on_event(const d::MarketEvent& event) noexcept
{
    if (failure_) {
        return MarketDataError::ADAPTER_FAILED;
    }
    if (const auto error = observe(clock_->now())) {
        return error;
    }
    return dispatch(event, *latest_time_);
}

MarketStateResult RecordedMarketDataAdapter::snapshot(d::InstrumentId instrument) noexcept
{
    if (failure_) {
        return MarketDataError::ADAPTER_FAILED;
    }
    const d::Timestamp now = clock_->now();
    if (const auto error = observe(now)) {
        return *error;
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
    const bool stale = *age > max_staleness_;
    const bool crossed = s.bid.price && s.ask.price && !(*s.bid.price < *s.ask.price);
    const d::MarketValidity validity{s.trade.price.has_value() && !s.trade.invalid &&
                                         !s.bid.invalid && !s.ask.invalid && !stale,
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
        hash_record(hasher_, encode_market_state(state.value()));
        return MarketStateResult{state.value()};
    } catch (...) {
        return latch(MarketDataError::RESOURCE_EXHAUSTED);
    }
}

std::optional<MarketDataError>
RecordedMarketDataAdapter::load(std::span<const RecordedTick> ticks) noexcept
{
    if (failure_) {
        return MarketDataError::ADAPTER_FAILED;
    }
    std::optional<d::Timestamp> previous;
    if (!recording_.empty()) {
        previous = recording_.back().receive_time;
    }
    for (const RecordedTick& t : ticks) {
        if (!t.instrument.is_valid() || !t.feed_sequence.is_valid() || !known_type(t.type) ||
            (previous && t.receive_time < *previous)) {
            return MarketDataError::RECORD_MALFORMED;
        }
        previous = t.receive_time;
    }
    try {
        recording_.insert(recording_.end(), ticks.begin(), ticks.end());
    } catch (...) {
        return latch(MarketDataError::RESOURCE_EXHAUSTED);
    }
    return std::nullopt;
}

PumpResult RecordedMarketDataAdapter::pump() noexcept
{
    if (failure_) {
        return MarketDataError::ADAPTER_FAILED;
    }
    const d::Timestamp now = clock_->now();
    if (const auto error = observe(now)) {
        return *error;
    }
    PumpReport report{0, 0};
    while (next_tick_ < recording_.size() && !(now < recording_[next_tick_].receive_time)) {
        const RecordedTick& t = recording_[next_tick_];
        const auto header = next_header(t.receive_time);
        if (!header) {
            return *failure_;
        }
        const auto event = d::MarketEvent::create(*header, t.instrument, t.type, t.price, t.size,
                                                  t.exchange_time, t.receive_time, t.feed_sequence);
        if (!event.has_value()) {
            return latch(MarketDataError::ADAPTER_FAILED);
        }
        const auto outcome = dispatch(event.value(), now);
        if (failure_) {
            return *failure_;
        }
        ++next_tick_;
        if (outcome) {
            ++report.dropped;
        } else {
            ++report.applied;
        }
    }
    return report;
}

std::optional<d::Sha256Digest> RecordedMarketDataAdapter::digest() const noexcept
{
    audit::Sha256 hasher = hasher_;
    return hasher.finish();
}

}  // namespace trading_platform::adapters
