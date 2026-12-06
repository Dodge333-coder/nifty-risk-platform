#pragma once

// DhanHQ v2 market feed transport port (TPLAT-063; ADR-0004 E2, E4 and
// Addendum 1).
//
// The only way the DhanHQ v2 market-data adapter reaches the venue feed. The
// adapter builds a DhanFeedSubscription value and reads DhanFeedFrame values;
// it never opens a connection itself. Implementations: in-memory mock
// transports in tests (100% of offline tests). A transport that opens a
// connection is not authorized (ADR-0004 E4): it would be built outside the
// offline build, under its own ADR and human-approved ticket, after TPLAT-044.
// Only tests and a future composition root may provide a transport (ADR-0004
// E2).
//
// Framing boundary (as for the Socket.IO port, TPLAT-062 Gate 0 B6): the
// transport owns the connection protocol (the subscription request, the
// keep-alive exchange, authentication, and reconnection). It delivers
// discrete frames: one binary feed packet, a keep-alive, a connection opened,
// or a connection lost. Nothing here parses or writes a wire packet, and
// nothing here carries a credential: authenticating the connection is the
// transport's job and is live work (ADR-0004 E5; TPLAT-044 section 7).
//
// The interface is plain values and is polled: there are no callbacks, no
// threads, and no blocking. poll() returns at once, with no frame when none is
// pending. Nothing here names a host, a path, or a credential.
//
// Header only; no I/O and no clock reads. Not thread-safe.

#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

namespace trading_platform::adapters {

// Feed detail requested for every instrument of a subscription. Numeric values
// may be reported; never change or reuse them. The request codes the venue
// uses for each mode are the transport's concern.
enum class DhanFeedMode : std::uint8_t {
    TICKER = 0,  // Last traded price and time.
    QUOTE = 1,   // Ticker plus last traded quantity and session statistics.
    FULL = 2,    // Quote plus five levels of market depth.
};

inline constexpr std::uint8_t dhan_feed_mode_count = 3;

constexpr std::string_view to_string(DhanFeedMode v) noexcept
{
    switch (v) {
    case DhanFeedMode::TICKER:
        return "TICKER";
    case DhanFeedMode::QUOTE:
        return "QUOTE";
    case DhanFeedMode::FULL:
        return "FULL";
    }
    return "INVALID";
}

// One venue instrument key: exchange segment and security identifier.
struct DhanFeedInstrument {
    std::uint8_t exchange_segment;
    std::int32_t security_id;

    friend bool operator==(const DhanFeedInstrument&, const DhanFeedInstrument&) = default;
};

// What to subscribe to: one mode for every listed instrument.
struct DhanFeedSubscription {
    DhanFeedMode mode;
    std::vector<DhanFeedInstrument> instruments;

    friend bool operator==(const DhanFeedSubscription&, const DhanFeedSubscription&) = default;
};

// Whether open() started a connection attempt. Numeric values may be reported;
// never change or reuse them.
enum class DhanFeedOpenStatus : std::uint8_t {
    STARTED = 0,      // A connection attempt began; frames follow through poll().
    NOT_STARTED = 1,  // Refused before any byte left the process.
};

inline constexpr std::uint8_t dhan_feed_open_status_count = 2;

constexpr std::string_view to_string(DhanFeedOpenStatus v) noexcept
{
    switch (v) {
    case DhanFeedOpenStatus::STARTED:
        return "STARTED";
    case DhanFeedOpenStatus::NOT_STARTED:
        return "NOT_STARTED";
    }
    return "INVALID";
}

// Kinds of frame. Numeric values may be reported; never change or reuse them.
enum class DhanFeedFrameKind : std::uint8_t {
    CONNECTED = 0,     // The connection is open and subscribed.
    PACKET = 1,        // One binary feed packet: payload holds its bytes.
    HEARTBEAT = 2,     // A keep-alive was seen.
    DISCONNECTED = 3,  // The connection closed or failed.
};

inline constexpr std::uint8_t dhan_feed_frame_kind_count = 4;

constexpr std::string_view to_string(DhanFeedFrameKind v) noexcept
{
    switch (v) {
    case DhanFeedFrameKind::CONNECTED:
        return "CONNECTED";
    case DhanFeedFrameKind::PACKET:
        return "PACKET";
    case DhanFeedFrameKind::HEARTBEAT:
        return "HEARTBEAT";
    case DhanFeedFrameKind::DISCONNECTED:
        return "DISCONNECTED";
    }
    return "INVALID";
}

// One frame as received. payload is empty unless kind is PACKET; it holds
// exactly one packet, byte for byte. The frame owns its bytes, so it stays
// valid after the next poll().
struct DhanFeedFrame {
    DhanFeedFrameKind kind;
    std::vector<std::uint8_t> payload;

    friend bool operator==(const DhanFeedFrame&, const DhanFeedFrame&) = default;
};

// Port implemented by every DhanHQ v2 feed transport. Not thread-safe. No
// member may throw; failures are values or DISCONNECTED frames.
class DhanFeedTransportPort {
  public:
    virtual ~DhanFeedTransportPort() = default;

    [[nodiscard]] virtual DhanFeedOpenStatus
    open(const DhanFeedSubscription& subscription) noexcept = 0;

    // The next pending frame, or nullopt when none is pending (never waits).
    [[nodiscard]] virtual std::optional<DhanFeedFrame> poll() noexcept = 0;

    // Ends the connection, if any. A DISCONNECTED frame may follow.
    virtual void close() noexcept = 0;

  protected:
    // Copy and move only through a concrete type (no slicing through the port).
    DhanFeedTransportPort() = default;
    DhanFeedTransportPort(const DhanFeedTransportPort&) = default;
    DhanFeedTransportPort(DhanFeedTransportPort&&) = default;
    DhanFeedTransportPort& operator=(const DhanFeedTransportPort&) = default;
    DhanFeedTransportPort& operator=(DhanFeedTransportPort&&) = default;
};

}  // namespace trading_platform::adapters
