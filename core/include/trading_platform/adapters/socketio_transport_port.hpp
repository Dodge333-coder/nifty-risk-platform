#pragma once

// Socket.IO transport port (TPLAT-062; ADR-0004 E2, E4).
//
// The only way a Socket.IO translation layer reaches a venue stream. A
// translation layer builds a SocketIoSubscription value and reads
// SocketIoFrame values; it never opens a connection itself. Implementations:
// in-memory mock transports in tests (100% of offline tests). A transport that
// opens a connection is not authorized (ADR-0004 E4): it would be built
// outside the offline build, under its own ADR and human-approved ticket,
// after TPLAT-044. Only tests and a future composition root may provide a
// transport (ADR-0004 E2).
//
// Framing boundary (TPLAT-062 Gate 0 B6): the transport owns the packet
// protocol (Engine.IO packet types, ping and pong, namespace packets,
// reconnection). It delivers discrete, already decoded frames: an event name
// with its JSON payload text, a keep-alive, a connection opened, or a
// connection lost. Nothing here parses or writes a wire packet.
//
// Binary attachments (TPLAT-085; ADR-0004 E2-A2): when an event carries
// binary attachments, the transport reassembles the event from its
// placeholder packet and its attachment frames, strips the Engine.IO
// binary-frame prefix from each, and delivers them, in order, with the event.
// It never interprets an attachment. A translator that reads text payloads
// ignores them.
//
// The interface is plain values and is polled: there are no callbacks, no
// threads, and no blocking. poll() returns at once, with no frame when none is
// pending. Every value is opaque to the transport: an injected namespace and
// injected event names (both from runtime configuration; ADR-0004 E3),
// parameter names and values, and frame text. Nothing here names a host, a
// path, or a credential.
//
// Header only; no I/O and no clock reads. Not thread-safe.

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace trading_platform::adapters {

// One named connection parameter. A parameter may carry a session token: it
// is never logged, journaled, or placed in error text (ADR-0004 E5).
struct SocketIoParameter {
    std::string name;
    std::string value;

    friend bool operator==(const SocketIoParameter&, const SocketIoParameter&) = default;
};

// What to connect to and listen for. `namespace_name` and `events` are
// injected configuration; `parameters` are the connection's authentication
// and options.
struct SocketIoSubscription {
    std::string namespace_name;
    std::vector<std::string> events;
    std::vector<SocketIoParameter> parameters;

    friend bool operator==(const SocketIoSubscription&, const SocketIoSubscription&) = default;
};

// Whether open() started a connection attempt. Numeric values may be reported;
// never change or reuse them.
enum class SocketIoOpenStatus : std::uint8_t {
    STARTED = 0,      // A connection attempt began; frames follow through poll().
    NOT_STARTED = 1,  // Refused before any byte left the process.
};

inline constexpr std::uint8_t socketio_open_status_count = 2;

constexpr std::string_view to_string(SocketIoOpenStatus v) noexcept
{
    switch (v) {
    case SocketIoOpenStatus::STARTED:
        return "STARTED";
    case SocketIoOpenStatus::NOT_STARTED:
        return "NOT_STARTED";
    }
    return "INVALID";
}

// Kinds of frame. Numeric values may be reported; never change or reuse them.
enum class SocketIoFrameKind : std::uint8_t {
    CONNECTED = 0,     // The connection is open and subscribed.
    EVENT = 1,         // One decoded event: event_name and payload are set.
    HEARTBEAT = 2,     // A keep-alive was seen.
    DISCONNECTED = 3,  // The connection closed or failed.
};

inline constexpr std::uint8_t socketio_frame_kind_count = 4;

constexpr std::string_view to_string(SocketIoFrameKind v) noexcept
{
    switch (v) {
    case SocketIoFrameKind::CONNECTED:
        return "CONNECTED";
    case SocketIoFrameKind::EVENT:
        return "EVENT";
    case SocketIoFrameKind::HEARTBEAT:
        return "HEARTBEAT";
    case SocketIoFrameKind::DISCONNECTED:
        return "DISCONNECTED";
    }
    return "INVALID";
}

// One frame as received. event_name, payload, and attachments are empty
// unless kind is EVENT; attachments is empty unless the event had binary
// attachments (TPLAT-085), each one the attachment's bytes as received. The
// frame owns its text and bytes, so it stays valid after the next poll().
struct SocketIoFrame {
    SocketIoFrameKind kind;
    std::string event_name;
    std::string payload;
    std::vector<std::vector<std::uint8_t>> attachments;

    friend bool operator==(const SocketIoFrame&, const SocketIoFrame&) = default;
};

// Port implemented by every Socket.IO transport. Not thread-safe. No member
// may throw; failures are values or DISCONNECTED frames.
class SocketIoTransportPort {
  public:
    virtual ~SocketIoTransportPort() = default;

    [[nodiscard]] virtual SocketIoOpenStatus
    open(const SocketIoSubscription& subscription) noexcept = 0;

    // The next pending frame, or nullopt when none is pending (never waits).
    [[nodiscard]] virtual std::optional<SocketIoFrame> poll() noexcept = 0;

    // Ends the connection, if any. A DISCONNECTED frame may follow.
    virtual void close() noexcept = 0;

  protected:
    // Copy and move only through a concrete type (no slicing through the port).
    SocketIoTransportPort() = default;
    SocketIoTransportPort(const SocketIoTransportPort&) = default;
    SocketIoTransportPort(SocketIoTransportPort&&) = default;
    SocketIoTransportPort& operator=(const SocketIoTransportPort&) = default;
    SocketIoTransportPort& operator=(SocketIoTransportPort&&) = default;
};

}  // namespace trading_platform::adapters
