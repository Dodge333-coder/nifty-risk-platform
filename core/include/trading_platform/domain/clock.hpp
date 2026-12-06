#pragma once

// Clock port, deterministic manual clock, and time-reliability monitor
// (TPLAT-011; component-boundaries.md section 4; INV-02, INV-18).
//
// Domain code never reads time from the operating system. It receives a Clock
// by injection and asks it for now(). This header contains no clock reads:
// the production wall-clock adapter (SystemClock) lives outside the domain,
// under trading_platform/adapters/, and must never be injected into replay or
// simulation. clock_test scans the domain headers for ambient time calls.
//
// Nothing here is thread-safe; each instance is used from one thread.

#include <trading_platform/domain/primitives.hpp>

#include <cstdint>
#include <optional>
#include <string_view>

namespace trading_platform::domain {

// ---------------------------------------------------------------------------
// Clock port
// ---------------------------------------------------------------------------

// Source of the current time (UTC nanoseconds since the Unix epoch). Readings
// are not guaranteed to be monotonic; TimeReliabilityMonitor checks them.
class Clock {
  public:
    virtual ~Clock() = default;

    virtual Timestamp now() const noexcept = 0;

  protected:
    // Copy and move only through a concrete type (no slicing through Clock).
    Clock() = default;
    Clock(const Clock&) = default;
    Clock(Clock&&) = default;
    Clock& operator=(const Clock&) = default;
    Clock& operator=(Clock&&) = default;
};

// ---------------------------------------------------------------------------
// ManualClock: deterministic fake for unit tests, simulation, and replay
// ---------------------------------------------------------------------------

// Time moves only when the owner moves it. There is no default start time;
// the start is always explicit.
//
// With an auto-step, each now() returns the current time and then advances it
// by the step, so a simulated loop sees strictly increasing readings without
// calling advance(). If the next step would overflow, the clock stops at its
// last value and auto_step_exhausted() becomes true.
class ManualClock final : public Clock {
  public:
    explicit constexpr ManualClock(Timestamp start) noexcept : now_{start} {}

    // Returns nullopt unless auto_step is positive.
    static constexpr std::optional<ManualClock> with_auto_step(Timestamp start,
                                                               Duration auto_step) noexcept
    {
        if (auto_step.nanoseconds() <= 0) {
            return std::nullopt;
        }
        ManualClock clock{start};
        clock.auto_step_ = auto_step;
        return clock;
    }

    Timestamp now() const noexcept override
    {
        const Timestamp reading = now_;
        if (auto_step_ && !auto_step_exhausted_) {
            const auto next = now_.checked_add(*auto_step_);
            if (next) {
                now_ = *next;
            } else {
                auto_step_exhausted_ = true;
            }
        }
        return reading;
    }

    // The current time without auto-stepping.
    constexpr Timestamp peek() const noexcept { return now_; }

    // Sets any time, including an earlier one (to simulate a clock jump).
    constexpr void set_time(Timestamp new_time) noexcept { now_ = new_time; }

    // Moves forward by delta. Returns false, leaving the time unchanged, if
    // delta is negative or the result would overflow. Use set_time() to move
    // backward.
    [[nodiscard]] constexpr bool advance(Duration delta) noexcept
    {
        if (delta.is_negative()) {
            return false;
        }
        const auto next = now_.checked_add(delta);
        if (!next) {
            return false;
        }
        now_ = *next;
        return true;
    }

    constexpr std::optional<Duration> auto_step() const noexcept { return auto_step_; }
    constexpr bool auto_step_exhausted() const noexcept { return auto_step_exhausted_; }

  private:
    // Mutable only so that auto-stepping works through the const Clock port.
    mutable Timestamp now_;
    std::optional<Duration> auto_step_;
    mutable bool auto_step_exhausted_ = false;
};

// ---------------------------------------------------------------------------
// Time reliability (INV-18)
// ---------------------------------------------------------------------------

// Status of a TimeReliabilityMonitor. Only RELIABLE permits trading; every
// other value maps to RMS_TIME_UNRELIABLE (rejection-taxonomy.md).
enum class TimeHealth : std::uint8_t {
    NO_OBSERVATION = 0,     // No reading yet: reliability not established.
    RELIABLE = 1,           // Every reading so far was within bounds.
    BACKWARD_JUMP = 2,      // A reading was earlier than the previous one.
    FORWARD_JUMP = 3,       // A reading exceeded the previous one by more than the limit.
    INTERVAL_OVERFLOW = 4,  // The interval between two readings does not fit in int64.
};

constexpr std::string_view to_string(TimeHealth v) noexcept
{
    switch (v) {
    case TimeHealth::NO_OBSERVATION:
        return "NO_OBSERVATION";
    case TimeHealth::RELIABLE:
        return "RELIABLE";
    case TimeHealth::BACKWARD_JUMP:
        return "BACKWARD_JUMP";
    case TimeHealth::FORWARD_JUMP:
        return "FORWARD_JUMP";
    case TimeHealth::INTERVAL_OVERFLOW:
        return "INTERVAL_OVERFLOW";
    }
    return "INVALID";
}

// Checks successive clock readings for backward jumps and for forward jumps
// larger than max_forward_jump. Equal consecutive readings are allowed.
//
// Fails closed: the monitor is unreliable until its first reading, and the
// first anomaly latches. Later readings are then ignored and the anomaly is
// kept as evidence. Recovery ("stable time for configured period + human
// enable") is outside this class; it is done by constructing a new monitor.
//
// The limit must exceed the longest expected interval between readings, or a
// quiet period is reported as a forward jump. Offset against an external
// reference time (risk-limit-schema.md max_clock_offset_ms) is not checked
// here; it needs a reference-time port.
class TimeReliabilityMonitor {
  public:
    // Returns nullopt unless max_forward_jump is positive.
    static constexpr std::optional<TimeReliabilityMonitor>
    create(Duration max_forward_jump) noexcept
    {
        if (max_forward_jump.nanoseconds() <= 0) {
            return std::nullopt;
        }
        return TimeReliabilityMonitor{max_forward_jump};
    }

    // Records one reading and returns the resulting (possibly latched) status.
    constexpr TimeHealth observe(Timestamp reading) noexcept
    {
        if (status_ != TimeHealth::NO_OBSERVATION && status_ != TimeHealth::RELIABLE) {
            return status_;
        }
        if (last_good_) {
            const auto interval = reading.checked_since(*last_good_);
            if (!interval) {
                return latch(TimeHealth::INTERVAL_OVERFLOW, reading);
            }
            if (interval->is_negative()) {
                return latch(TimeHealth::BACKWARD_JUMP, reading);
            }
            if (*interval > max_forward_jump_) {
                return latch(TimeHealth::FORWARD_JUMP, reading);
            }
        }
        last_good_ = reading;
        status_ = TimeHealth::RELIABLE;
        return status_;
    }

    // Takes one reading from clock (a ManualClock with an auto-step advances).
    TimeHealth observe(const Clock& clock) noexcept { return observe(clock.now()); }

    constexpr TimeHealth status() const noexcept { return status_; }
    constexpr bool is_reliable() const noexcept { return status_ == TimeHealth::RELIABLE; }

    // RMS_TIME_UNRELIABLE unless the status is RELIABLE.
    constexpr std::optional<RejectionCode> rejection() const noexcept
    {
        if (is_reliable()) {
            return std::nullopt;
        }
        return RejectionCode::RMS_TIME_UNRELIABLE;
    }

    constexpr Duration max_forward_jump() const noexcept { return max_forward_jump_; }

    // Last reading that passed the checks, if any.
    constexpr std::optional<Timestamp> last_good() const noexcept { return last_good_; }

    // The reading that caused the latched anomaly, if any.
    constexpr std::optional<Timestamp> anomalous_reading() const noexcept
    {
        return anomalous_reading_;
    }

  private:
    explicit constexpr TimeReliabilityMonitor(Duration max_forward_jump) noexcept
        : max_forward_jump_{max_forward_jump}
    {
    }

    constexpr TimeHealth latch(TimeHealth anomaly, Timestamp reading) noexcept
    {
        status_ = anomaly;
        anomalous_reading_ = reading;
        return status_;
    }

    Duration max_forward_jump_;
    TimeHealth status_ = TimeHealth::NO_OBSERVATION;
    std::optional<Timestamp> last_good_;
    std::optional<Timestamp> anomalous_reading_;
};

}  // namespace trading_platform::domain
