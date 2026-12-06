#pragma once

// Bounded stream frame queue with a connection-generation fence (ADR-0005 H4,
// H6, H7; spec section 6.2 stream receive queue).
//
// The network receive thread pushes frames; the caller's poll() pops them and
// never waits. Every connection attempt is one generation:
// - frames are delivered in arrival order;
// - each generation ends with exactly one DISCONNECTED frame, after every
//   frame of that generation and before any frame of a later one;
// - once a generation is closed, a frame pushed for it is refused (the
//   fence): nothing late from an old connection reaches the caller;
// - a full queue never drops a frame silently: the push that does not fit
//   closes the generation, so a DISCONNECTED frame follows, and the producer
//   is told to drop the connection.
//
// The DISCONNECTED frame is a prototype given at construction and does not
// count against the capacity, so it always fits.
//
// Thread-safe. Header only. Nothing here throws except allocation failure,
// which push() reports as FULL.

#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>
#include <utility>

namespace live_transport {

enum class PushResult : std::uint8_t {
    ACCEPTED = 0,
    FULL = 1,    // Did not fit: the generation is now closed (DISCONNECTED queued).
    FENCED = 2,  // The generation is not the current one, or is already closed.
};

template <typename Frame> class FrameQueue {
  public:
    FrameQueue(std::size_t capacity, Frame disconnected) noexcept
        : capacity_{capacity}, disconnected_{std::move(disconnected)}
    {}

    FrameQueue(const FrameQueue&) = delete;
    FrameQueue& operator=(const FrameQueue&) = delete;

    // Starts a new generation and returns its number (from 1). If the current
    // generation is still open, it is closed first.
    std::uint64_t begin_generation() noexcept
    {
        std::lock_guard lock{mutex_};
        close_locked();
        ++generation_;
        open_ = true;
        return generation_;
    }

    PushResult push(std::uint64_t generation, Frame frame) noexcept
    {
        std::lock_guard lock{mutex_};
        if (!open_ || generation != generation_) {
            return PushResult::FENCED;
        }
        if (data_frames_ >= capacity_) {
            close_locked();
            return PushResult::FULL;
        }
        try {
            entries_.push_back(Entry{false, std::move(frame)});
        } catch (...) {
            close_locked();
            return PushResult::FULL;
        }
        ++data_frames_;
        return PushResult::ACCEPTED;
    }

    // Closes `generation` if it is the current open one. Returns true if this
    // call queued its DISCONNECTED frame.
    bool close_generation(std::uint64_t generation) noexcept
    {
        std::lock_guard lock{mutex_};
        if (!open_ || generation != generation_) {
            return false;
        }
        return close_locked();
    }

    // The next frame, or nullopt when none is pending. Never waits.
    std::optional<Frame> pop() noexcept
    {
        std::lock_guard lock{mutex_};
        if (entries_.empty()) {
            return std::nullopt;
        }
        Entry entry = std::move(entries_.front());
        entries_.pop_front();
        if (!entry.disconnected) {
            --data_frames_;
        }
        return std::optional<Frame>{std::move(entry.frame)};
    }

    [[nodiscard]] std::size_t size() const noexcept
    {
        std::lock_guard lock{mutex_};
        return entries_.size();
    }

    [[nodiscard]] std::size_t capacity() const noexcept { return capacity_; }

    [[nodiscard]] std::uint64_t generation() const noexcept
    {
        std::lock_guard lock{mutex_};
        return generation_;
    }

    [[nodiscard]] bool generation_open() const noexcept
    {
        std::lock_guard lock{mutex_};
        return open_;
    }

  private:
    struct Entry {
        bool disconnected;
        Frame frame;
    };

    bool close_locked() noexcept
    {
        if (!open_) {
            return false;
        }
        open_ = false;
        try {
            entries_.push_back(Entry{true, disconnected_});
        } catch (...) {
            // Out of memory: make room by dropping the newest data frames of
            // this generation, never the order of what stays. The caller
            // still sees DISCONNECTED as the last frame of the generation.
            while (!entries_.empty() && !entries_.back().disconnected) {
                entries_.pop_back();
                --data_frames_;
                try {
                    entries_.push_back(Entry{true, disconnected_});
                    return true;
                } catch (...) {
                }
            }
            return false;
        }
        return true;
    }

    mutable std::mutex mutex_;
    std::size_t capacity_;
    Frame disconnected_;
    std::deque<Entry> entries_;
    std::size_t data_frames_{0};
    std::uint64_t generation_{0};
    bool open_{false};
};

}  // namespace live_transport
