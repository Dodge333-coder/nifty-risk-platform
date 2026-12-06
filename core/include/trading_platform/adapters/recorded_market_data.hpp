#pragma once

// Recorded synthetic market-data source (TPLAT-032; component-boundaries.md
// sections 1, 2 and 4; rejection-taxonomy.md RMS_MARKET_STALE and
// RMS_MARKET_INVALID).
//
// RecordedMarketDataAdapter implements the market-data port over a recording:
// a list of synthetic ticks the caller loads (built in code, or parsed from
// recording text by parse_recording()). It is an adapter
// (adapter_recorded_market_data): only orchestration and tests may depend on
// it (scripts/check_dependency_direction.py). It never opens a file: reading
// a recording from disk is the caller's job.
//
// Rules, each failing closed:
//
//   - Time comes only from the injected domain::Clock. Every reading must be
//     at or after the latest one seen; an earlier one is CLOCK_REGRESSION,
//     which latches: every later call returns ADAPTER_FAILED.
//     RESOURCE_EXHAUSTED and IDENTITY_EXHAUSTED latch the same way.
//   - load() appends ticks to the pending recording. Every tick needs a valid
//     instrument and feed sequence, and receive times never decrease (within
//     the call and against ticks already loaded); otherwise RECORD_MALFORMED
//     and nothing is loaded.
//   - pump() reads the clock once and dispatches, in load order, every
//     pending tick whose receive time is at or before that reading. Each tick
//     becomes a domain::MarketEvent with the next contract ID and sequence of
//     the adapter's identity and produced_at equal to its receive time. A
//     tick the state refuses (NOT_SUBSCRIBED, SEQUENCE_REGRESSION) is counted
//     as dropped; the pump continues.
//   - An event is applied to its instrument only if the instrument is
//     subscribed, its receive time is not after the clock reading
//     (FUTURE_EVENT), and its feed sequence is after the last applied one
//     (SEQUENCE_REGRESSION, which also marks the instrument out of sequence).
//     Feed sequences are tracked per instrument. An applied event sets
//     in_sequence to whether it is exactly one after the last applied one
//     (the first event of an instrument is in sequence), so a gap marks the
//     instrument out of sequence until the next contiguous event.
//   - Each event type (TRADE, BEST_BID, BEST_ASK) has its own slot. An event
//     with a positive price and positive size stores its price and clears the
//     slot's invalid flag; any other price or size sets the flag and keeps
//     the previous price (zero or negative data, RMS_MARKET_INVALID).
//   - snapshot() judges the state at the clock reading `now`:
//       age          now - the latest receive time of any applied event
//       stale        age > max_staleness
//       price_valid  a trade price is stored, no slot is flagged invalid, and
//                    not stale
//       in_sequence  as above
//       not_crossed  false when both a bid and an ask are stored and
//                    bid >= ask (a locked book counts as crossed)
//     last_valid_price is the stored trade price (kept when stale or
//     flagged, so RMS sees the age), as_of is `now`, and the header carries
//     the next contract ID and sequence with produced_at `now`. NO_DATA
//     before any event was applied.
//   - digest() is SHA-256 over every dispatched event and every produced
//     snapshot, in call order, each encoded as described at
//     encode_market_event() and encode_market_state() and preceded by its
//     length (u32, little-endian). Identical recordings, subscriptions, and
//     clock readings give identical digests.
//
// No file or network I/O, no ambient time, no randomness. Not thread-safe.

#include <trading_platform/audit/sha256.hpp>
#include <trading_platform/domain/clock.hpp>
#include <trading_platform/domain/contracts.hpp>
#include <trading_platform/domain/primitives.hpp>
#include <trading_platform/market_data/market_data_port.hpp>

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
// Recordings
// ---------------------------------------------------------------------------

// One recorded observation, as received.
struct RecordedTick {
    domain::InstrumentId instrument;
    domain::MarketEventType type;
    domain::Price price;
    domain::Quantity size;
    domain::Timestamp exchange_time;
    domain::Timestamp receive_time;
    domain::SequenceNumber feed_sequence;

    friend constexpr bool operator==(const RecordedTick&, const RecordedTick&) = default;
};

// The ticks of a recording, or the 1-based number of the first line that is
// not well formed. Reading the ticks of a failed parse (or the line of a
// successful one) is a programming error and aborts in every build mode.
class ParsedRecording {
  public:
    ParsedRecording(std::vector<RecordedTick> ticks) : state_{std::move(ticks)} {}
    static ParsedRecording failure(std::size_t line) { return ParsedRecording{Line{line}}; }

    bool has_value() const noexcept
    {
        return std::holds_alternative<std::vector<RecordedTick>>(state_);
    }

    const std::vector<RecordedTick>& ticks() const
    {
        const auto* v = std::get_if<std::vector<RecordedTick>>(&state_);
        if (v == nullptr) {
            std::abort();
        }
        return *v;
    }

    std::size_t failed_line() const
    {
        const Line* l = std::get_if<Line>(&state_);
        if (l == nullptr) {
            std::abort();
        }
        return l->number;
    }

  private:
    struct Line {
        std::size_t number;
    };

    explicit ParsedRecording(Line line) : state_{line} {}

    std::variant<std::vector<RecordedTick>, Line> state_;
};

// Parses recording text: one tick per line, lines separated by '\n', seven
// comma-separated fields with no spaces:
//
//   feed_sequence,instrument,type,price,size,exchange_ns,receive_ns
//
// feed_sequence and instrument are positive decimal integers (u64); type is
// TRADE, BEST_BID, or BEST_ASK; price is exact decimal with at most four
// fractional digits (domain::Price::parse); size, exchange_ns, and
// receive_ns are decimal integers (i64) with an optional leading '-'. Empty
// lines and lines starting with '#' are skipped. A carriage return anywhere,
// or any other deviation, fails the whole parse. May throw std::bad_alloc.
ParsedRecording parse_recording(std::string_view text);

// IDs for the contracts the adapter produces (events from ticks, and
// snapshots). All must be valid (non-zero).
struct RecordedMarketDataIdentity {
    domain::ProducerId producer;
    domain::ContractId first_contract_id;
    domain::SequenceNumber first_sequence;
};

// ---------------------------------------------------------------------------
// Canonical encodings
// ---------------------------------------------------------------------------

inline constexpr std::uint8_t market_data_encoding_version = 1;
inline constexpr std::uint8_t market_event_record_tag = 1;
inline constexpr std::uint8_t market_state_record_tag = 2;

// Canonical bytes of one dispatched event, all integers little-endian: tag
// (u8, 1), version (u8), event ID (u64), producer (u64), sequence (u64),
// produced_at (i64), instrument (u64), type (u8), price (i64 units), size
// (i64), exchange time (i64), receive time (i64), feed sequence (u64),
// outcome (u8: 0 applied, otherwise 1 + the MarketDataError value). May throw
// std::bad_alloc.
std::vector<std::uint8_t> encode_market_event(const domain::MarketEvent& event,
                                              std::optional<market_data::MarketDataError> outcome);

// Canonical bytes of one snapshot, all integers little-endian: tag (u8, 2),
// version (u8), state ID (u64), producer (u64), sequence (u64), produced_at
// (i64), instrument (u64), last valid price (u8 presence, then i64 units),
// as_of (i64), age (i64), price_valid, in_sequence, not_crossed (u8 each).
// May throw std::bad_alloc.
std::vector<std::uint8_t> encode_market_state(const domain::MarketState& state);

// ---------------------------------------------------------------------------
// RecordedMarketDataAdapter
// ---------------------------------------------------------------------------

// Ticks handled by one pump() call.
struct PumpReport {
    std::uint64_t applied;
    std::uint64_t dropped;

    friend constexpr bool operator==(const PumpReport&, const PumpReport&) = default;
};

// The report of one pump() call, or the error that stopped it. Ticks
// dispatched before a latching error stay dispatched. Reading the report of a
// failed result (or the error of a successful one) aborts in every build mode.
class PumpResult {
  public:
    PumpResult(PumpReport report) : state_{report} {}
    PumpResult(market_data::MarketDataError error) : state_{error} {}

    bool has_value() const noexcept { return std::holds_alternative<PumpReport>(state_); }

    const PumpReport& report() const
    {
        const auto* v = std::get_if<PumpReport>(&state_);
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
    std::variant<PumpReport, market_data::MarketDataError> state_;
};

class RecordedMarketDataAdapter final : public market_data::MarketDataPort {
  public:
    // nullopt unless every identity field is valid and max_staleness is not
    // negative. The clock must outlive the adapter; it is only read.
    static std::optional<RecordedMarketDataAdapter> create(const domain::Clock& clock,
                                                           RecordedMarketDataIdentity identity,
                                                           domain::Duration max_staleness) noexcept;

    [[nodiscard]] std::optional<market_data::MarketDataError>
    subscribe(domain::InstrumentId instrument) noexcept override;

    [[nodiscard]] std::optional<market_data::MarketDataError>
    on_event(const domain::MarketEvent& event) noexcept override;

    [[nodiscard]] market_data::MarketStateResult
    snapshot(domain::InstrumentId instrument) noexcept override;

    // Appends ticks to the pending recording (see the rules above).
    [[nodiscard]] std::optional<market_data::MarketDataError>
    load(std::span<const RecordedTick> ticks) noexcept;

    // Dispatches every pending tick due at the clock reading.
    [[nodiscard]] PumpResult pump() noexcept;

    // Digest of every dispatched event and produced snapshot so far.
    std::optional<domain::Sha256Digest> digest() const noexcept;

    domain::Duration max_staleness() const noexcept { return max_staleness_; }
    std::size_t ticks_pending() const noexcept { return recording_.size() - next_tick_; }
    std::uint64_t events_applied() const noexcept { return events_applied_; }
    std::uint64_t events_dropped() const noexcept { return events_dropped_; }
    std::optional<domain::Timestamp> latest_time() const noexcept { return latest_time_; }
    bool failed() const noexcept { return failure_.has_value(); }
    // The error that latched the adapter, if any.
    std::optional<market_data::MarketDataError> failure() const noexcept { return failure_; }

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
    };

    RecordedMarketDataAdapter(const domain::Clock& clock, RecordedMarketDataIdentity identity,
                              domain::Duration max_staleness) noexcept;

    market_data::MarketDataError latch(market_data::MarketDataError error) noexcept;
    // Checks a time against the latest one seen and records it.
    std::optional<market_data::MarketDataError> observe(domain::Timestamp now) noexcept;
    // The next contract header, advancing the identity; latches when exhausted.
    std::optional<domain::ContractHeader> next_header(domain::Timestamp produced_at) noexcept;
    // Applies one event at clock reading `now` and hashes it with its outcome.
    std::optional<market_data::MarketDataError> dispatch(const domain::MarketEvent& event,
                                                         domain::Timestamp now) noexcept;
    std::optional<market_data::MarketDataError> apply(const domain::MarketEvent& event,
                                                      domain::Timestamp now) noexcept;

    const domain::Clock* clock_;
    domain::ProducerId producer_;
    domain::Duration max_staleness_;
    std::optional<std::uint64_t> next_contract_id_;
    std::optional<domain::SequenceNumber> next_sequence_;

    std::map<std::uint64_t, InstrumentState> instruments_;
    std::vector<RecordedTick> recording_;
    std::size_t next_tick_ = 0;

    audit::Sha256 hasher_;
    std::uint64_t events_applied_ = 0;
    std::uint64_t events_dropped_ = 0;
    std::optional<domain::Timestamp> latest_time_;
    std::optional<market_data::MarketDataError> failure_;
};

}  // namespace trading_platform::adapters
