#pragma once

// Dual-feed market-data merge (TPLAT-086; ADR-0004 Addendum 2, A2-3: DhanHQ
// v2 the primary market-data source, the Symphony XTS Market Data API the
// secondary, read-only source; Gate 0 rulings 1-6).
//
// DualFeedMarketData implements the market-data port over two feed sources.
// It is not an adapter: it reads no wire and knows no venue. Each feed source
// (in practice the DhanHQ adapter for the primary and the XTS adapter for the
// secondary) is given one of the merge's sinks (market_data::MarketEventSink,
// sink()) and reports to it what it applied; the merge keeps its own state per
// instrument from those reports and answers snapshot() from it. It performs no
// I/O, reads time only from an injected domain::Clock, uses runtime checks
// only (no assert), and writes no text. Only tests may depend on it until a
// composition root wires it (scripts/check_dependency_direction.py).
//
// Slots and first arrival (rulings 1 and 3). Each instrument has one slot per
// event type (TRADE, BEST_BID, BEST_ASK). A slot remembers the last
// `recent_values` values it applied, newest first: price, size, receive time,
// and which feed brought it. An observation from a feed:
//   - matches a remembered value when its price and size are equal and its
//     receive time is at most `match_window` after that value's (a receive
//     time before it counts as no time at all). A match is not applied: it
//     never reverts the slot, whichever value it matches. The first match of
//     a value by the other feed is a confirmation, and the lead (the
//     difference of the receive times) is credited to the feed that brought
//     the value. Any other match is a repeat. A match of an older value than
//     the newest is also counted as late (a late value suppressed; a genuine
//     A, B, A move inside the window is suppressed the same way).
//   - otherwise is a change: it is applied to the merged state as a new event
//     (the merge's own contract identity, the instrument's next merged feed
//     sequence, and the observation's type, price, size, exchange time, and
//     receive time) and becomes the slot's newest value; the feed wins. A
//     value pushed out of the slot's memory that the other feed never
//     confirmed is counted as unconfirmed for the feed that brought it.
//   - While a slot is flagged invalid, every valid observation is a change
//     (no match can keep an invalid slot invalid). An observation with a
//     price that is not positive or a negative size is a change that flags
//     the slot invalid and keeps its previous price (RMS_MARKET_INVALID, as
//     in the recorded source); it is never remembered.
//   - A TRADE change whose exchange time equals that of the slot's newest
//     value, brought by the other feed, at a different price is also counted
//     as a disagreement. The exchange times of the two feeds are compared as
//     given: they agree only if both sources put trade times on the same
//     clock, which is not confirmed (TPLAT-086 handoff). BEST_BID and
//     BEST_ASK carry no comparable exchange time (the DhanHQ source stamps
//     them with the last trade time), so they are never compared.
//
// Freshness and failover (rulings 2 and A2-3). For each feed and instrument
// the merge keeps the receive time of its last observation (applied,
// matched, or unchanged; on_unchanged() counts) and whether it waits for
// fresh data after a gap of that feed (on_gap(), for every instrument). A feed
// is fresh for an instrument when it has an observation, does not wait, and
// its last observation is at most `max_staleness` old. With `failover`
// false (the default the composition root must choose), an instrument is
// valid only while the primary feed is fresh for it: whatever the secondary
// reports, a stale primary makes it stale. With `failover` true, either feed
// being fresh is enough.
//
// Direct events (ruling 4). on_event() applies an observation that came from
// neither feed (tests, replay) under the same slot rules, without crediting a
// feed and without making a feed fresh, so with failover false it can never
// make an instrument valid by itself. It returns nullopt when the observation
// was applied or matched (accepted; a match changes nothing).
//
// The port rules otherwise follow the recorded source (TPLAT-032):
//   - Observations for an instrument that is not subscribed are refused
//     (NOT_SUBSCRIBED) and counted. An observation whose receive time is later
//     than the clock reading is refused (FUTURE_EVENT) and counted. Feed
//     sequences are the merge's own, contiguous per instrument from 1, so a
//     source's numbering never matters.
//   - snapshot() judges the merged state at the clock reading `now`: age is
//     now minus the latest receive time of any accepted observation (a
//     change, a match, or a repeat) or unchanged report, since a source
//     that repeats a value shows it is still current; price_valid
//     needs a trade price, no slot flagged invalid, an age at most
//     max_staleness, and the failover rule above; in_sequence is false while
//     the required feed (the primary; with failover, both) waits for fresh
//     data after a gap; not_crossed as the recorded source (a locked book is
//     crossed). NO_DATA before any change was applied.
//   - A clock reading earlier than one already seen, identity exhaustion, or
//     allocation failure latches: every later call returns ADAPTER_FAILED and
//     sink reports are ignored.
//   - digest() is SHA-256 over every applied change and every produced
//     snapshot, in call order, in the recorded source's canonical encodings,
//     each preceded by its length (u32, little-endian).
//
// Statistics (ruling 5): per feed and event type only (bounded memory):
// observations, wins, confirmations, repeats, late values, unconfirmed
// values, disagreements, invalid values, refusals, and the lead of the
// feed's winning values over the other feed's confirmations (count, sum,
// maximum, and a histogram over the injected bucket bounds, from which p50 and
// p90 are read as bucket upper bounds). Per feed also: unchanged reports,
// gaps, the last observation, and the longest silence between two
// observations of any instrument. Lead resolution is the caller's pump
// cadence: both sources stamp a receive time with one clock reading per pump.
//
// Not thread-safe. The sinks live as long as the merge (and stay valid when
// it is moved); a source must not report to a sink after the merge is gone.

#include <trading_platform/audit/sha256.hpp>
#include <trading_platform/domain/clock.hpp>
#include <trading_platform/domain/contracts.hpp>
#include <trading_platform/domain/primitives.hpp>
#include <trading_platform/market_data/market_data_port.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <optional>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace trading_platform::market_data_merge {

// ---------------------------------------------------------------------------
// Feeds, errors, and results
// ---------------------------------------------------------------------------

// The two feeds. Numeric values may be reported; never change or reuse them.
enum class Feed : std::uint8_t {
    PRIMARY = 0,    // DhanHQ v2 (A2-3).
    SECONDARY = 1,  // Symphony XTS Market Data API (A2-3).
};

inline constexpr std::uint8_t feed_count = 2;

constexpr std::string_view to_string(Feed v) noexcept
{
    switch (v) {
    case Feed::PRIMARY:
        return "PRIMARY";
    case Feed::SECONDARY:
        return "SECONDARY";
    }
    return "INVALID";
}

// Why a configuration was refused. Numeric values may be reported; never
// change or reuse them.
enum class DualFeedError : std::uint8_t {
    CONFIG_IDENTITY_INVALID = 0,   // A producer, contract ID, or first sequence is zero.
    CONFIG_STALENESS_INVALID = 1,  // The staleness limit is negative.
    CONFIG_RECENT_INVALID = 2,     // Zero, or above max_dual_feed_recent_values.
    CONFIG_WINDOW_INVALID = 3,     // Not positive, or above max_dual_feed_match_window_ns.
    CONFIG_BUCKETS_INVALID = 4,    // None, too many, not positive, or not increasing.
    RESOURCE_EXHAUSTED = 5,        // Allocation failed while creating the merge.
};

inline constexpr std::uint8_t dual_feed_error_count = 6;

constexpr std::string_view to_string(DualFeedError v) noexcept
{
    switch (v) {
    case DualFeedError::CONFIG_IDENTITY_INVALID:
        return "CONFIG_IDENTITY_INVALID";
    case DualFeedError::CONFIG_STALENESS_INVALID:
        return "CONFIG_STALENESS_INVALID";
    case DualFeedError::CONFIG_RECENT_INVALID:
        return "CONFIG_RECENT_INVALID";
    case DualFeedError::CONFIG_WINDOW_INVALID:
        return "CONFIG_WINDOW_INVALID";
    case DualFeedError::CONFIG_BUCKETS_INVALID:
        return "CONFIG_BUCKETS_INVALID";
    case DualFeedError::RESOURCE_EXHAUSTED:
        return "RESOURCE_EXHAUSTED";
    }
    return "INVALID";
}

// A value, or why there is none. Reading the value of a failure (or the error
// of a value) is a programming error and aborts in every build mode.
template <typename T> class DualFeedResult {
  public:
    DualFeedResult(T value) : state_{std::move(value)} {}
    DualFeedResult(DualFeedError error) : state_{error} {}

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

    DualFeedError error() const
    {
        const DualFeedError* e = std::get_if<DualFeedError>(&state_);
        if (e == nullptr) {
            std::abort();
        }
        return *e;
    }

  private:
    std::variant<T, DualFeedError> state_;
};

// ---------------------------------------------------------------------------
// Injected configuration (ADR-0004 E3)
// ---------------------------------------------------------------------------

inline constexpr std::size_t max_dual_feed_recent_values = 16;
inline constexpr std::int64_t max_dual_feed_match_window_ns = 60LL * 1'000'000'000;
inline constexpr std::size_t max_dual_feed_lead_buckets = 32;

// Every field is required; there are no defaults. The Gate 0 recommendations
// (8 remembered values, a 2-second window, failover off) are the caller's to
// inject.
struct DualFeedConfig {
    // Identity of the contracts the merge produces (changes and snapshots).
    domain::ProducerId producer;
    domain::ContractId first_contract_id;
    domain::SequenceNumber first_sequence;
    // Longest age before the merged state, or a feed for an instrument, is
    // stale; not negative.
    domain::Duration max_staleness;
    // A2-3 switch: false requires the primary feed fresh; true accepts either.
    bool failover;
    // Values remembered per slot, 1..max_dual_feed_recent_values.
    std::size_t recent_values;
    // Longest receive-time difference for a match; positive, at most
    // max_dual_feed_match_window_ns.
    domain::Duration match_window;
    // Upper bounds of the lead histogram buckets, positive and strictly
    // increasing; 1..max_dual_feed_lead_buckets. A last bucket above the last
    // bound is implied.
    std::vector<domain::Duration> lead_bucket_bounds;
};

// ---------------------------------------------------------------------------
// Statistics
// ---------------------------------------------------------------------------

// Leads of one feed's winning values over the other feed's confirmations.
// buckets[i] counts leads at most bounds[i] (and above bounds[i - 1]);
// buckets[bucket_count - 1] counts leads above the last bound.
struct DualFeedLeadStats {
    std::uint64_t count = 0;
    std::int64_t sum_ns = 0;  // Saturates at the int64 maximum.
    std::int64_t max_ns = 0;
    std::size_t bucket_count = 0;
    std::array<std::uint64_t, max_dual_feed_lead_buckets + 1> buckets{};

    friend bool operator==(const DualFeedLeadStats&, const DualFeedLeadStats&) = default;
};

struct DualFeedTypeStats {
    std::uint64_t observations = 0;   // Every report of this type (refusals included).
    std::uint64_t wins = 0;           // Changes this feed applied first.
    std::uint64_t confirmations = 0;  // First matches of the other feed's values.
    std::uint64_t repeats = 0;        // Other matches (not applied).
    std::uint64_t late = 0;           // Matches of an older value (would have reverted).
    std::uint64_t unconfirmed = 0;    // Own values forgotten without a confirmation.
    std::uint64_t disagreements = 0;  // TRADE only: same exchange time, other price.
    std::uint64_t invalid = 0;        // Changes with an invalid price or size.
    std::uint64_t refused = 0;        // NOT_SUBSCRIBED or FUTURE_EVENT.
    DualFeedLeadStats lead;

    friend bool operator==(const DualFeedTypeStats&, const DualFeedTypeStats&) = default;
};

struct DualFeedFeedStats {
    std::array<DualFeedTypeStats, 3> types{};  // Indexed by domain::MarketEventType.
    std::uint64_t unchanged = 0;               // on_unchanged() reports for subscribed instruments.
    std::uint64_t gaps = 0;                    // on_gap() reports.
    std::optional<domain::Timestamp> last_observation;
    domain::Duration longest_silence{0};

    friend bool operator==(const DualFeedFeedStats&, const DualFeedFeedStats&) = default;
};

struct DualFeedReport {
    std::array<DualFeedFeedStats, feed_count> feeds{};  // Indexed by Feed.
    std::uint64_t changes_applied = 0;  // Changes applied to the merged state (all sources).
    std::uint64_t direct_events = 0;    // on_event() calls accepted.

    friend bool operator==(const DualFeedReport&, const DualFeedReport&) = default;
};

// The lead at or below which at least numerator/denominator of the leads lie,
// as the upper bound of its bucket (the maximum lead for the last bucket);
// nullopt when there is no lead or the fraction is not in (0, 1].
[[nodiscard]] std::optional<domain::Duration>
lead_percentile(const DualFeedLeadStats& stats, const std::vector<domain::Duration>& bounds,
                std::uint32_t numerator, std::uint32_t denominator) noexcept;

// ---------------------------------------------------------------------------
// DualFeedMarketData
// ---------------------------------------------------------------------------

class DualFeedMarketData final : public market_data::MarketDataPort {
  public:
    // Validates the configuration. The clock must outlive the merge; it is
    // only read.
    [[nodiscard]] static DualFeedResult<DualFeedMarketData>
    create(DualFeedConfig config, const domain::Clock& clock) noexcept;

    DualFeedMarketData(DualFeedMarketData&&) noexcept;
    DualFeedMarketData& operator=(DualFeedMarketData&&) noexcept;
    DualFeedMarketData(const DualFeedMarketData&) = delete;
    DualFeedMarketData& operator=(const DualFeedMarketData&) = delete;
    ~DualFeedMarketData() override;

    // The sink to give the source of `feed`. Valid for the merge's lifetime.
    market_data::MarketEventSink& sink(Feed feed) noexcept;

    [[nodiscard]] std::optional<market_data::MarketDataError>
    subscribe(domain::InstrumentId instrument) noexcept override;

    [[nodiscard]] std::optional<market_data::MarketDataError>
    on_event(const domain::MarketEvent& event) noexcept override;

    [[nodiscard]] market_data::MarketStateResult
    snapshot(domain::InstrumentId instrument) noexcept override;

    // True when `feed` is fresh for the instrument at the clock reading now
    // (false when not subscribed or latched). Reads the clock.
    bool feed_fresh(Feed feed, domain::InstrumentId instrument) noexcept;

    const DualFeedReport& report() const noexcept;
    const DualFeedConfig& config() const noexcept;
    std::optional<domain::Sha256Digest> digest() const noexcept;
    bool failed() const noexcept;
    std::optional<market_data::MarketDataError> failure() const noexcept;

  private:
    struct Core;  // On the heap: the sinks keep their address when the merge moves.

    explicit DualFeedMarketData(std::unique_ptr<Core> core) noexcept;

    std::unique_ptr<Core> core_;
};

}  // namespace trading_platform::market_data_merge
