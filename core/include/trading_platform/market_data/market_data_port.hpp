#pragma once

// Market-data port (TPLAT-032; component-boundaries.md section 1, MarketEvent
// and MarketState; section 2, market-data; section 4, "every external effect
// is behind an interface (port): clock, market feed, ...").
//
// The only interface through which market data enters the platform. A source
// subscribes instruments, dispatches domain::MarketEvent observations into the
// port, and polls the latest domain::MarketState snapshot per instrument.
// Concrete sources (the recorded synthetic source for tests, PAPER, and
// REPLAY; a future broker feed) implement it; nothing except orchestration and
// tests depends on a concrete source (scripts/check_dependency_direction.py).
//
// Nothing is pushed: events enter only through on_event() (or a source's own
// ingest call) and snapshots leave only through snapshot(), when the caller
// asks. This keeps every step explicit and replayable.
//
// Every call fails closed: an error is returned as a value and is never
// thrown. Header only; no I/O, no sockets, and no clock reads (a source reads
// time only from an injected domain::Clock).

#include <trading_platform/domain/contracts.hpp>
#include <trading_platform/domain/primitives.hpp>

#include <cstdint>
#include <cstdlib>
#include <optional>
#include <string_view>
#include <utility>
#include <variant>

namespace trading_platform::market_data {

// Why a market-data call failed. Numeric values are reported and may be
// journaled; never change or reuse them. RECORD_MALFORMED is raised only by
// recorded sources, whose input is a recording.
enum class MarketDataError : std::uint8_t {
    INVALID_INSTRUMENT = 0,   // The instrument ID is not valid (zero).
    ALREADY_SUBSCRIBED = 1,   // subscribe() for an instrument already subscribed.
    NOT_SUBSCRIBED = 2,       // Event or snapshot for an instrument not subscribed.
    NO_DATA = 3,              // Snapshot before any event was applied for the instrument.
    SEQUENCE_REGRESSION = 4,  // Feed sequence not after the last applied one (event dropped).
    FUTURE_EVENT = 5,         // Receive time later than the clock reading (event dropped).
    CLOCK_REGRESSION = 6,     // A clock reading earlier than one already seen (latches).
    ADAPTER_FAILED = 7,       // An earlier error latched; every call now fails.
    RESOURCE_EXHAUSTED = 8,   // Allocation failed (latches).
    IDENTITY_EXHAUSTED = 9,   // Contract ID or sequence would overflow (latches).
    TIME_OVERFLOW = 10,       // The data age does not fit in a Duration.
    RECORD_MALFORMED = 11,    // A recorded tick or recording is not well formed.
};

inline constexpr std::uint8_t market_data_error_count = 12;

constexpr std::string_view to_string(MarketDataError v) noexcept
{
    switch (v) {
    case MarketDataError::INVALID_INSTRUMENT:
        return "INVALID_INSTRUMENT";
    case MarketDataError::ALREADY_SUBSCRIBED:
        return "ALREADY_SUBSCRIBED";
    case MarketDataError::NOT_SUBSCRIBED:
        return "NOT_SUBSCRIBED";
    case MarketDataError::NO_DATA:
        return "NO_DATA";
    case MarketDataError::SEQUENCE_REGRESSION:
        return "SEQUENCE_REGRESSION";
    case MarketDataError::FUTURE_EVENT:
        return "FUTURE_EVENT";
    case MarketDataError::CLOCK_REGRESSION:
        return "CLOCK_REGRESSION";
    case MarketDataError::ADAPTER_FAILED:
        return "ADAPTER_FAILED";
    case MarketDataError::RESOURCE_EXHAUSTED:
        return "RESOURCE_EXHAUSTED";
    case MarketDataError::IDENTITY_EXHAUSTED:
        return "IDENTITY_EXHAUSTED";
    case MarketDataError::TIME_OVERFLOW:
        return "TIME_OVERFLOW";
    case MarketDataError::RECORD_MALFORMED:
        return "RECORD_MALFORMED";
    }
    return "INVALID";
}

// A snapshot, or why none was produced. Reading the state of a failed result
// (or the error of a successful one) is a programming error and aborts in
// every build mode.
class MarketStateResult {
  public:
    MarketStateResult(domain::MarketState state) : state_{std::move(state)} {}
    MarketStateResult(MarketDataError error) : state_{error} {}

    bool has_value() const noexcept { return std::holds_alternative<domain::MarketState>(state_); }

    const domain::MarketState& value() const
    {
        const auto* v = std::get_if<domain::MarketState>(&state_);
        if (v == nullptr) {
            std::abort();
        }
        return *v;
    }

    MarketDataError error() const
    {
        const MarketDataError* e = std::get_if<MarketDataError>(&state_);
        if (e == nullptr) {
            std::abort();
        }
        return *e;
    }

  private:
    std::variant<domain::MarketState, MarketDataError> state_;
};

// Port implemented by every market-data source. Not thread-safe.
class MarketDataPort {
  public:
    virtual ~MarketDataPort() = default;

    // Starts tracking an instrument. Events and snapshots for an instrument
    // that was never subscribed are refused (NOT_SUBSCRIBED).
    [[nodiscard]] virtual std::optional<MarketDataError>
    subscribe(domain::InstrumentId instrument) noexcept = 0;

    // Dispatches one observation. Returns nullopt when it was applied to the
    // instrument's state. An error means it was not applied; a
    // SEQUENCE_REGRESSION still marks the instrument out of sequence.
    [[nodiscard]] virtual std::optional<MarketDataError>
    on_event(const domain::MarketEvent& event) noexcept = 0;

    // The latest state of a subscribed instrument, judged at the source's
    // current clock reading (freshness, sequence, crossed book). Each
    // successful call produces a new MarketState with a new contract ID.
    [[nodiscard]] virtual MarketStateResult snapshot(domain::InstrumentId instrument) noexcept = 0;

  protected:
    // Copy and move only through a concrete type (no slicing through the port).
    MarketDataPort() = default;
    MarketDataPort(const MarketDataPort&) = default;
    MarketDataPort(MarketDataPort&&) = default;
    MarketDataPort& operator=(const MarketDataPort&) = default;
    MarketDataPort& operator=(MarketDataPort&&) = default;
};

// Observer of what a feed source applies (TPLAT-086; ADR-0004 Addendum 2,
// A2-3). A feed source that is given a sink calls it on the caller's thread,
// inside the call that handled the feed, after the fact: the sink cannot
// refuse, change, or delay what the source did, and the source ignores it
// otherwise. A source without a sink behaves exactly as before. Events
// dispatched through on_event() are not reported: only feed observations are.
// Not thread-safe.
class MarketEventSink {
  public:
    virtual ~MarketEventSink() = default;

    // An event the source applied to its state from its feed.
    virtual void on_applied(const domain::MarketEvent& event) noexcept = 0;

    // A feed packet for a subscribed instrument that the source decoded but
    // that changed nothing, so no event was emitted (a change-only source).
    virtual void on_unchanged(domain::InstrumentId instrument,
                              domain::Timestamp receive_time) noexcept = 0;

    // The source lost continuity (a gap) or latched: every instrument waits
    // for fresh data from it.
    virtual void on_gap() noexcept = 0;

  protected:
    MarketEventSink() = default;
    MarketEventSink(const MarketEventSink&) = default;
    MarketEventSink(MarketEventSink&&) = default;
    MarketEventSink& operator=(const MarketEventSink&) = default;
    MarketEventSink& operator=(MarketEventSink&&) = default;
};

}  // namespace trading_platform::market_data
