// Dual-feed market-data merge (TPLAT-086). See
// include/trading_platform/market_data_merge/dual_feed_market_data.hpp for the
// rules.

#include <trading_platform/audit/sha256.hpp>
#include <trading_platform/domain/clock.hpp>
#include <trading_platform/domain/contracts.hpp>
#include <trading_platform/domain/primitives.hpp>
#include <trading_platform/market_data/market_data_port.hpp>
#include <trading_platform/market_data_merge/dual_feed_market_data.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace trading_platform::market_data_merge {

namespace d = domain;
using market_data::MarketDataError;
using market_data::MarketStateResult;

namespace {

constexpr std::size_t type_count = 3;

// Who brought a remembered value: a feed (its index), or a direct event.
constexpr std::uint8_t source_direct = feed_count;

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

bool known_feed(Feed feed) noexcept { return static_cast<std::size_t>(feed) < feed_count; }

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

std::vector<std::uint8_t> encode_event(const d::MarketEvent& event)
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
    put_u8(out, 0);  // Applied (no refusal is recorded).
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

// The receive-time difference `later - earlier`; a negative one counts as no
// time at all. nullopt on overflow.
std::optional<d::Duration> lead_between(d::Timestamp earlier, d::Timestamp later) noexcept
{
    if (later < earlier) {
        return d::Duration{0};
    }
    return later.checked_since(earlier);
}

void record_lead(DualFeedLeadStats& s, const std::vector<d::Duration>& bounds,
                 d::Duration lead) noexcept
{
    ++s.count;
    const std::int64_t ns = lead.nanoseconds();
    s.sum_ns = ns > std::numeric_limits<std::int64_t>::max() - s.sum_ns
                   ? std::numeric_limits<std::int64_t>::max()
                   : s.sum_ns + ns;
    if (ns > s.max_ns) {
        s.max_ns = ns;
    }
    std::size_t bucket = bounds.size();
    for (std::size_t i = 0; i < bounds.size(); ++i) {
        if (lead <= bounds[i]) {
            bucket = i;
            break;
        }
    }
    ++s.buckets[bucket];
}

}  // namespace

// ---------------------------------------------------------------------------
// Percentiles
// ---------------------------------------------------------------------------

std::optional<d::Duration> lead_percentile(const DualFeedLeadStats& stats,
                                           const std::vector<d::Duration>& bounds,
                                           std::uint32_t numerator,
                                           std::uint32_t denominator) noexcept
{
    if (stats.count == 0 || numerator == 0 || denominator == 0 || numerator > denominator ||
        bounds.size() > max_dual_feed_lead_buckets || stats.bucket_count != bounds.size() + 1) {
        return std::nullopt;
    }
    // The rank of the wanted lead, ceil(count * numerator / denominator),
    // without overflow (count fits in 64 bits, numerator in 32).
    const std::uint64_t whole = stats.count / denominator;
    const std::uint64_t part = stats.count % denominator;
    const std::uint64_t rank =
        whole * numerator + (part * numerator + denominator - 1) / denominator;
    std::uint64_t seen = 0;
    for (std::size_t i = 0; i < stats.bucket_count; ++i) {
        seen += stats.buckets[i];
        if (seen >= rank) {
            return i < bounds.size() ? bounds[i] : d::Duration{stats.max_ns};
        }
    }
    return std::nullopt;  // The buckets do not add up to the count.
}

// ---------------------------------------------------------------------------
// Core
// ---------------------------------------------------------------------------

struct DualFeedMarketData::Core {
    // One remembered value of a slot.
    struct Remembered {
        std::int64_t price_units = 0;
        std::int64_t size = 0;
        std::int64_t receive_ns = 0;
        std::int64_t exchange_ns = 0;
        std::uint8_t source = source_direct;
        bool confirmed = false;
    };

    struct Slot {
        std::optional<d::Price> price;
        bool invalid = false;
        // Newest first; `count` are in use.
        std::array<Remembered, max_dual_feed_recent_values> recent{};
        std::size_t count = 0;
    };

    struct FeedState {
        std::optional<d::Timestamp> last;
        bool awaiting_fresh = false;
    };

    struct InstrumentState {
        std::array<Slot, type_count> slots{};
        std::optional<d::SequenceNumber> last_sequence;
        // Whether a change was ever applied (NO_DATA until then).
        bool has_change = false;
        // The latest receive time of any accepted observation or unchanged
        // report: a match or a repeat shows the data is still current.
        std::optional<d::Timestamp> last_seen;
        std::array<FeedState, feed_count> feeds{};
    };

    // Reports of one source; a feed outside Feed is ignored.
    class FeedSink final : public market_data::MarketEventSink {
      public:
        FeedSink(Core& core, Feed feed) noexcept : core_{&core}, feed_{feed} {}

        void on_applied(const d::MarketEvent& event) noexcept override
        {
            core_->from_feed(feed_, event);
        }
        void on_unchanged(d::InstrumentId instrument, d::Timestamp receive_time) noexcept override
        {
            core_->unchanged(feed_, instrument, receive_time);
        }
        void on_gap() noexcept override { core_->gap(feed_); }

      private:
        Core* core_;
        Feed feed_;
    };

    Core(DualFeedConfig c, const d::Clock& clock_ref)
        : config{std::move(c)}, clock{&clock_ref},
          sinks{{FeedSink{*this, Feed::PRIMARY}, FeedSink{*this, Feed::SECONDARY},
                 FeedSink{*this, static_cast<Feed>(feed_count)}}},
          next_contract_id{config.first_contract_id.value()}, next_sequence{config.first_sequence}
    {
        for (DualFeedFeedStats& feed : report.feeds) {
            for (DualFeedTypeStats& type : feed.types) {
                type.lead.bucket_count = config.lead_bucket_bounds.size() + 1;
            }
        }
    }

    Core(const Core&) = delete;
    Core& operator=(const Core&) = delete;

    MarketDataError latch(MarketDataError error) noexcept;
    std::optional<MarketDataError> observe(d::Timestamp now) noexcept;
    std::optional<d::ContractHeader> next_header(d::Timestamp produced_at) noexcept;
    bool fresh(const FeedState& feed, d::Timestamp now) const noexcept;
    void refresh(InstrumentState& s, Feed feed, d::Timestamp receive_time) noexcept;
    std::optional<MarketDataError> accept(const d::MarketEvent& event, std::uint8_t source,
                                          d::Timestamp now) noexcept;
    std::optional<MarketDataError> apply_change(InstrumentState& s, Slot& slot,
                                                const d::MarketEvent& event, bool valid,
                                                d::Timestamp now) noexcept;
    void remember(Slot& slot, std::size_t type, const d::MarketEvent& event,
                  std::uint8_t source) noexcept;
    void from_feed(Feed feed, const d::MarketEvent& event) noexcept;
    void unchanged(Feed feed, d::InstrumentId instrument, d::Timestamp receive_time) noexcept;
    void gap(Feed feed) noexcept;

    DualFeedConfig config;
    const d::Clock* clock;
    std::array<FeedSink, feed_count + 1> sinks;
    std::optional<std::uint64_t> next_contract_id;
    std::optional<d::SequenceNumber> next_sequence;

    std::map<std::uint64_t, InstrumentState> instruments;
    audit::Sha256 hasher;
    DualFeedReport report;
    std::optional<d::Timestamp> latest_time;
    std::optional<MarketDataError> failure;
};

MarketDataError DualFeedMarketData::Core::latch(MarketDataError error) noexcept
{
    if (!failure) {
        failure = error;
    }
    return error;
}

std::optional<MarketDataError> DualFeedMarketData::Core::observe(d::Timestamp now) noexcept
{
    if (latest_time && now < *latest_time) {
        return latch(MarketDataError::CLOCK_REGRESSION);
    }
    latest_time = now;
    return std::nullopt;
}

std::optional<d::ContractHeader>
DualFeedMarketData::Core::next_header(d::Timestamp produced_at) noexcept
{
    if (!next_contract_id || !next_sequence) {
        latch(MarketDataError::IDENTITY_EXHAUSTED);
        return std::nullopt;
    }
    const auto header = d::ContractHeader::create(d::ContractId{*next_contract_id}, config.producer,
                                                  *next_sequence, produced_at);
    if (!header.has_value()) {
        latch(MarketDataError::ADAPTER_FAILED);
        return std::nullopt;
    }
    next_contract_id = *next_contract_id == std::numeric_limits<std::uint64_t>::max()
                           ? std::nullopt
                           : std::optional<std::uint64_t>{*next_contract_id + 1u};
    next_sequence = next_sequence->next();
    return header.value();
}

bool DualFeedMarketData::Core::fresh(const FeedState& feed, d::Timestamp now) const noexcept
{
    if (!feed.last || feed.awaiting_fresh) {
        return false;
    }
    const auto age = now.checked_since(*feed.last);
    return age && !age->is_negative() && *age <= config.max_staleness;
}

void DualFeedMarketData::Core::refresh(InstrumentState& s, Feed feed,
                                       d::Timestamp receive_time) noexcept
{
    FeedState& state = s.feeds[static_cast<std::size_t>(feed)];
    if (!state.last || *state.last < receive_time) {
        state.last = receive_time;
    }
    state.awaiting_fresh = false;

    DualFeedFeedStats& stats = report.feeds[static_cast<std::size_t>(feed)];
    if (stats.last_observation) {
        if (*stats.last_observation < receive_time) {
            const auto silence = receive_time.checked_since(*stats.last_observation);
            if (silence && stats.longest_silence < *silence) {
                stats.longest_silence = *silence;
            }
            stats.last_observation = receive_time;
        }
    } else {
        stats.last_observation = receive_time;
    }
}

void DualFeedMarketData::Core::remember(Slot& slot, std::size_t type, const d::MarketEvent& event,
                                        std::uint8_t source) noexcept
{
    if (slot.count == config.recent_values) {
        // The oldest value is forgotten.
        const Remembered& oldest = slot.recent[slot.count - 1];
        if (oldest.source < feed_count && !oldest.confirmed) {
            ++report.feeds[oldest.source].types[type].unconfirmed;
        }
        --slot.count;
    }
    for (std::size_t i = slot.count; i > 0; --i) {
        slot.recent[i] = slot.recent[i - 1];
    }
    slot.recent[0] = Remembered{event.price().units(),
                                event.size().value(),
                                event.receive_time().nanoseconds_since_epoch(),
                                event.exchange_time().nanoseconds_since_epoch(),
                                source,
                                false};
    ++slot.count;
}

std::optional<MarketDataError>
DualFeedMarketData::Core::apply_change(InstrumentState& s, Slot& slot, const d::MarketEvent& event,
                                       bool valid, d::Timestamp now) noexcept
{
    // The instrument's next merged feed sequence: the sources' own never matter.
    std::optional<d::SequenceNumber> sequence{d::SequenceNumber{1}};
    if (s.last_sequence) {
        sequence = s.last_sequence->next();
    }
    if (!sequence) {
        return latch(MarketDataError::IDENTITY_EXHAUSTED);
    }
    const auto header = next_header(now);
    if (!header) {
        return *failure;
    }
    const auto merged = d::MarketEvent::create(*header, event.instrument(), event.type(),
                                               event.price(), event.size(), event.exchange_time(),
                                               event.receive_time(), *sequence);
    if (!merged.has_value()) {
        return latch(MarketDataError::ADAPTER_FAILED);
    }
    try {
        hash_record(hasher, encode_event(merged.value()));
    } catch (...) {
        return latch(MarketDataError::RESOURCE_EXHAUSTED);
    }
    if (valid) {
        slot.price = event.price();
        slot.invalid = false;
    } else {
        slot.invalid = true;  // Invalid, zero, or negative data (RMS_MARKET_INVALID).
    }
    s.last_sequence = *sequence;
    s.has_change = true;
    ++report.changes_applied;
    return std::nullopt;
}

std::optional<MarketDataError> DualFeedMarketData::Core::accept(const d::MarketEvent& event,
                                                                std::uint8_t source,
                                                                d::Timestamp now) noexcept
{
    if (!known_type(event.type())) {
        return MarketDataError::RECORD_MALFORMED;
    }
    const auto found = instruments.find(event.instrument().value());
    if (found == instruments.end()) {
        return MarketDataError::NOT_SUBSCRIBED;
    }
    if (now < event.receive_time()) {
        return MarketDataError::FUTURE_EVENT;
    }
    InstrumentState& s = found->second;
    const auto type = static_cast<std::size_t>(event.type());
    Slot& slot = s.slots[type];
    const bool from_feed = source < feed_count;
    if (!s.last_seen || *s.last_seen < event.receive_time()) {
        s.last_seen = event.receive_time();
    }
    if (from_feed) {
        refresh(s, static_cast<Feed>(source), event.receive_time());
    }
    DualFeedTypeStats* stats = from_feed ? &report.feeds[source].types[type] : nullptr;
    const bool valid = event.price() > d::Price::from_units(0) && !event.size().is_negative();

    // A match is never applied (first arrival wins; a late value never
    // reverts the slot).
    if (valid && !slot.invalid) {
        for (std::size_t k = 0; k < slot.count; ++k) {
            Remembered& r = slot.recent[k];
            if (r.price_units != event.price().units() || r.size != event.size().value()) {
                continue;
            }
            const auto lead = lead_between(d::Timestamp{r.receive_ns}, event.receive_time());
            if (!lead || config.match_window < *lead) {
                continue;
            }
            if (stats != nullptr) {
                if (r.source < feed_count && r.source != source && !r.confirmed) {
                    r.confirmed = true;
                    ++stats->confirmations;
                    record_lead(report.feeds[r.source].types[type].lead, config.lead_bucket_bounds,
                                *lead);
                } else {
                    ++stats->repeats;
                }
                if (k > 0) {
                    ++stats->late;
                }
            }
            return std::nullopt;
        }
    }

    // A change.
    if (stats != nullptr) {
        if (!valid) {
            ++stats->invalid;
        } else {
            ++stats->wins;
            const Remembered& newest = slot.recent[0];
            if (event.type() == d::MarketEventType::TRADE && slot.count > 0 &&
                newest.source < feed_count && newest.source != source &&
                newest.exchange_ns == event.exchange_time().nanoseconds_since_epoch() &&
                newest.price_units != event.price().units()) {
                ++stats->disagreements;
            }
        }
    }
    if (const auto error = apply_change(s, slot, event, valid, now)) {
        return error;
    }
    if (valid) {
        remember(slot, type, event, source);
    }
    return std::nullopt;
}

void DualFeedMarketData::Core::from_feed(Feed feed, const d::MarketEvent& event) noexcept
{
    if (failure || !known_feed(feed) || !known_type(event.type())) {
        return;
    }
    const d::Timestamp now = clock->now();
    if (observe(now)) {
        return;
    }
    DualFeedTypeStats& stats =
        report.feeds[static_cast<std::size_t>(feed)].types[static_cast<std::size_t>(event.type())];
    ++stats.observations;
    const auto outcome = accept(event, static_cast<std::uint8_t>(feed), now);
    if (outcome == MarketDataError::NOT_SUBSCRIBED || outcome == MarketDataError::FUTURE_EVENT) {
        ++stats.refused;
    }
}

void DualFeedMarketData::Core::unchanged(Feed feed, d::InstrumentId instrument,
                                         d::Timestamp receive_time) noexcept
{
    if (failure || !known_feed(feed)) {
        return;
    }
    const d::Timestamp now = clock->now();
    if (observe(now)) {
        return;
    }
    const auto found = instruments.find(instrument.value());
    if (found == instruments.end() || now < receive_time) {
        return;
    }
    InstrumentState& s = found->second;
    if (!s.last_seen || *s.last_seen < receive_time) {
        s.last_seen = receive_time;
    }
    refresh(s, feed, receive_time);
    ++report.feeds[static_cast<std::size_t>(feed)].unchanged;
}

void DualFeedMarketData::Core::gap(Feed feed) noexcept
{
    if (failure || !known_feed(feed)) {
        return;
    }
    for (auto& entry : instruments) {
        entry.second.feeds[static_cast<std::size_t>(feed)].awaiting_fresh = true;
    }
    ++report.feeds[static_cast<std::size_t>(feed)].gaps;
}

// ---------------------------------------------------------------------------
// DualFeedMarketData
// ---------------------------------------------------------------------------

DualFeedResult<DualFeedMarketData> DualFeedMarketData::create(DualFeedConfig config,
                                                              const d::Clock& clock) noexcept
{
    if (!config.producer.is_valid() || !config.first_contract_id.is_valid() ||
        !config.first_sequence.is_valid()) {
        return DualFeedError::CONFIG_IDENTITY_INVALID;
    }
    if (config.max_staleness.is_negative()) {
        return DualFeedError::CONFIG_STALENESS_INVALID;
    }
    if (config.recent_values == 0 || config.recent_values > max_dual_feed_recent_values) {
        return DualFeedError::CONFIG_RECENT_INVALID;
    }
    if (config.match_window.nanoseconds() <= 0 ||
        config.match_window.nanoseconds() > max_dual_feed_match_window_ns) {
        return DualFeedError::CONFIG_WINDOW_INVALID;
    }
    const std::vector<d::Duration>& bounds = config.lead_bucket_bounds;
    if (bounds.empty() || bounds.size() > max_dual_feed_lead_buckets ||
        bounds.front().nanoseconds() <= 0) {
        return DualFeedError::CONFIG_BUCKETS_INVALID;
    }
    for (std::size_t i = 1; i < bounds.size(); ++i) {
        if (!(bounds[i - 1] < bounds[i])) {
            return DualFeedError::CONFIG_BUCKETS_INVALID;
        }
    }
    try {
        return DualFeedMarketData{std::make_unique<Core>(std::move(config), clock)};
    } catch (...) {
        return DualFeedError::RESOURCE_EXHAUSTED;
    }
}

DualFeedMarketData::DualFeedMarketData(std::unique_ptr<Core> core) noexcept : core_{std::move(core)}
{
}

DualFeedMarketData::DualFeedMarketData(DualFeedMarketData&&) noexcept = default;
DualFeedMarketData& DualFeedMarketData::operator=(DualFeedMarketData&&) noexcept = default;
DualFeedMarketData::~DualFeedMarketData() = default;

market_data::MarketEventSink& DualFeedMarketData::sink(Feed feed) noexcept
{
    // A value outside Feed gets a sink whose reports are ignored.
    return core_->sinks[known_feed(feed) ? static_cast<std::size_t>(feed) : feed_count];
}

std::optional<MarketDataError> DualFeedMarketData::subscribe(d::InstrumentId instrument) noexcept
{
    Core& c = *core_;
    if (c.failure) {
        return MarketDataError::ADAPTER_FAILED;
    }
    if (!instrument.is_valid()) {
        return MarketDataError::INVALID_INSTRUMENT;
    }
    if (c.instruments.contains(instrument.value())) {
        return MarketDataError::ALREADY_SUBSCRIBED;
    }
    try {
        c.instruments.emplace(instrument.value(), Core::InstrumentState{});
    } catch (...) {
        return c.latch(MarketDataError::RESOURCE_EXHAUSTED);
    }
    return std::nullopt;
}

std::optional<MarketDataError> DualFeedMarketData::on_event(const d::MarketEvent& event) noexcept
{
    Core& c = *core_;
    if (c.failure) {
        return MarketDataError::ADAPTER_FAILED;
    }
    if (const auto error = c.observe(c.clock->now())) {
        return error;
    }
    const auto outcome = c.accept(event, source_direct, *c.latest_time);
    if (!outcome) {
        ++c.report.direct_events;
    }
    return outcome;
}

MarketStateResult DualFeedMarketData::snapshot(d::InstrumentId instrument) noexcept
{
    Core& c = *core_;
    if (c.failure) {
        return MarketDataError::ADAPTER_FAILED;
    }
    const d::Timestamp now = c.clock->now();
    if (const auto error = c.observe(now)) {
        return *error;
    }
    if (!instrument.is_valid()) {
        return MarketDataError::INVALID_INSTRUMENT;
    }
    const auto found = c.instruments.find(instrument.value());
    if (found == c.instruments.end()) {
        return MarketDataError::NOT_SUBSCRIBED;
    }
    const Core::InstrumentState& s = found->second;
    if (!s.has_change || !s.last_seen) {
        return MarketDataError::NO_DATA;
    }
    // Not negative: every accepted receive time is at or before a reading
    // already seen, and readings never decrease.
    const auto age = now.checked_since(*s.last_seen);
    if (!age) {
        return MarketDataError::TIME_OVERFLOW;
    }
    const auto& primary = s.feeds[static_cast<std::size_t>(Feed::PRIMARY)];
    const auto& secondary = s.feeds[static_cast<std::size_t>(Feed::SECONDARY)];
    // A2-3: with failover off, only the primary feed can make data valid.
    const bool feed_ok = c.fresh(primary, now) || (c.config.failover && c.fresh(secondary, now));
    const bool in_sequence =
        !primary.awaiting_fresh || (c.config.failover && !secondary.awaiting_fresh);
    const auto& trade = s.slots[static_cast<std::size_t>(d::MarketEventType::TRADE)];
    const auto& bid = s.slots[static_cast<std::size_t>(d::MarketEventType::BEST_BID)];
    const auto& ask = s.slots[static_cast<std::size_t>(d::MarketEventType::BEST_ASK)];
    const bool stale = *age > c.config.max_staleness;
    const bool crossed = bid.price && ask.price && !(*bid.price < *ask.price);
    const d::MarketValidity validity{trade.price.has_value() && !trade.invalid && !bid.invalid &&
                                         !ask.invalid && !stale && feed_ok,
                                     in_sequence, !crossed};
    const auto header = c.next_header(now);
    if (!header) {
        return *c.failure;
    }
    const auto state =
        d::MarketState::create(*header, instrument, trade.price, now, *age, validity);
    if (!state.has_value()) {
        return c.latch(MarketDataError::ADAPTER_FAILED);
    }
    try {
        hash_record(c.hasher, encode_state(state.value()));
        return MarketStateResult{state.value()};
    } catch (...) {
        return c.latch(MarketDataError::RESOURCE_EXHAUSTED);
    }
}

bool DualFeedMarketData::feed_fresh(Feed feed, d::InstrumentId instrument) noexcept
{
    Core& c = *core_;
    if (c.failure || !known_feed(feed)) {
        return false;
    }
    const d::Timestamp now = c.clock->now();
    if (c.observe(now)) {
        return false;
    }
    const auto found = c.instruments.find(instrument.value());
    return found != c.instruments.end() &&
           c.fresh(found->second.feeds[static_cast<std::size_t>(feed)], now);
}

const DualFeedReport& DualFeedMarketData::report() const noexcept { return core_->report; }

const DualFeedConfig& DualFeedMarketData::config() const noexcept { return core_->config; }

std::optional<d::Sha256Digest> DualFeedMarketData::digest() const noexcept
{
    audit::Sha256 hasher = core_->hasher;
    return hasher.finish();
}

bool DualFeedMarketData::failed() const noexcept { return core_->failure.has_value(); }

std::optional<MarketDataError> DualFeedMarketData::failure() const noexcept
{
    return core_->failure;
}

}  // namespace trading_platform::market_data_merge
