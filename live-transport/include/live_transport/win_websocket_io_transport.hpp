#pragma once

// WinHTTP WebSocket implementation of the core's SocketIoTransportPort, and
// the stream machinery shared with the DhanHQ feed transport (ADR-0005 H4-H8,
// H10).
//
// Stream model (H4, H7):
// - open() validates the subscription and starts a supervisor thread; it
//   returns NOT_STARTED only if nothing left the process (invalid
//   subscription, already open, or the thread could not be started).
// - The supervisor connects, runs the protocol, and pushes decoded frames into
//   a bounded FrameQueue; poll() pops one frame and never waits.
// - Every connection attempt is one queue generation that ends with exactly
//   one DISCONNECTED frame (frame_queue.hpp). A reconnect never hides a
//   disconnect: DISCONNECTED is queued before the next attempt starts.
// - Reconnects use full-jitter backoff (backoff.hpp) with the injected base,
//   cap, and attempt count, counted per open(); after the last attempt the
//   transport stays disconnected until open() is called again.
// - A keep-alive watchdog drops a connection that receives nothing within the
//   injected keep-alive window.
// - No message is ever re-sent on reconnect except the protocol's own
//   handshake and subscription.
//
// Socket.IO framing: the public Engine.IO / Socket.IO protocol over a
// WebSocket. The venue's protocol version is not confirmed by the broker
// (open questions Q01-Q20). The version is chosen per transport through
// SocketIoOptions (LIVE-TR-008): Engine.IO v4 (the default, used by the XTS
// Interactive drills) or Engine.IO v3 (measured on the XTS market-data
// stream on 2026-10-06). The namespace, event names, and connection
// parameters come from the core's subscription (injected configuration
// there); the base URI is injected here.
//
// Engine.IO v3 differences: the client pings ("2") every pingInterval of the
// server's open packet and the server answers with a pong ("3"), which is the
// HEARTBEAT; the server connects the root namespace on its own ("40"), so the
// client sends a connect packet only for another namespace.
//
// Binary events (LIVE-TR-008; core ADR-0004 E2-A2, TPLAT-085), only when
// SocketIoOptions::binary_events is set: a BINARY_EVENT packet
// ("45<n>-[...]") is followed by n binary WebSocket messages. The transport
// collects them, strips the Engine.IO v3 message-type byte (0x04) from each
// (v4 has none), and delivers them, in order, as the event's attachments; it
// never interprets them. A text message while attachments are pending, a
// binary message without a pending event, or a missing prefix drops the
// connection. With binary_events an event name may also be a JSON integer
// (delivered as its decimal text, as the XTS market-data stream writes its
// message codes); without it, binary messages and numeric names fail closed
// as before.
//
// The WinHTTP connector and link are not exercised by offline tests: tests
// drive the supervisor and the protocols through in-memory links that open
// no socket.

#include <live_transport/backoff.hpp>
#include <live_transport/credential.hpp>
#include <live_transport/frame_queue.hpp>
#include <live_transport/redaction.hpp>
#include <live_transport/transport_config.hpp>

#include <trading_platform/adapters/socketio_transport_port.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <variant>
#include <vector>

namespace live_transport {

namespace detail {

enum class LinkMessageKind : std::uint8_t {
    TEXT = 0,
    BINARY = 1,
};

enum class LinkReceiveStatus : std::uint8_t {
    MESSAGE = 0,
    CLOSED = 1,     // The peer closed the connection.
    FAILED = 2,     // Error, timeout, or abort().
    TOO_LARGE = 3,  // A message above max_stream_message_bytes.
};

// One open WebSocket connection.
class StreamLink {
  public:
    virtual ~StreamLink() = default;
    virtual bool send_text(std::string_view text) noexcept = 0;
    // Blocks until one complete message arrives or the link ends.
    virtual LinkReceiveStatus receive(std::string& message, LinkMessageKind& kind) noexcept = 0;
    // Thread-safe. Ends the link; a blocked receive() returns FAILED.
    virtual void abort() noexcept = 0;
    [[nodiscard]] virtual std::uint32_t last_error() const noexcept = 0;

  protected:
    StreamLink() = default;
    StreamLink(const StreamLink&) = default;
    StreamLink& operator=(const StreamLink&) = default;
};

// Opens links. connect() blocks, bounded by the injected limits.
class StreamConnector {
  public:
    virtual ~StreamConnector() = default;
    [[nodiscard]] virtual std::unique_ptr<StreamLink> connect(std::string_view path_and_query,
                                                              std::uint32_t& os_error) noexcept = 0;
    // Thread-safe. Aborts a connect() in progress and refuses later ones
    // until rearm().
    virtual void cancel() noexcept = 0;
    virtual void rearm() noexcept = 0;

  protected:
    StreamConnector() = default;
    StreamConnector(const StreamConnector&) = default;
    StreamConnector& operator=(const StreamConnector&) = default;
};

template <typename Frame> class FrameEmitter {
  public:
    FrameEmitter(FrameQueue<Frame>& queue, std::uint64_t generation) noexcept
        : queue_{queue}, generation_{generation}
    {}

    // False if the frame was not queued (queue full or generation fenced):
    // the protocol must then drop the connection.
    bool emit(Frame frame) noexcept
    {
        return queue_.push(generation_, std::move(frame)) == PushResult::ACCEPTED;
    }

  private:
    FrameQueue<Frame>& queue_;
    std::uint64_t generation_;
};

// One stream protocol (Socket.IO or the DhanHQ feed). Called on the
// supervisor thread only.
template <typename Frame> class StreamProtocol {
  public:
    virtual ~StreamProtocol() = default;
    // A new connection attempt begins.
    virtual void reset() noexcept = 0;
    // The link is up. False drops the connection.
    virtual bool on_link_up(StreamLink& link, FrameEmitter<Frame>& out) noexcept = 0;
    // One complete message. False drops the connection.
    virtual bool on_message(StreamLink& link, LinkMessageKind kind, const std::string& message,
                            FrameEmitter<Frame>& out) noexcept = 0;
    // A client-side keep-alive the supervisor sends on the open link every
    // interval, if any (Engine.IO v3). Called from the watchdog thread, so an
    // implementation must make it safe to read concurrently with
    // on_message().
    [[nodiscard]] virtual std::optional<std::chrono::milliseconds>
    client_ping_interval() const noexcept
    {
        return std::nullopt;
    }
    [[nodiscard]] virtual std::string_view client_ping_text() const noexcept { return {}; }

  protected:
    StreamProtocol() = default;
    StreamProtocol(const StreamProtocol&) = default;
    StreamProtocol& operator=(const StreamProtocol&) = default;
};

struct SupervisorTimings {
    std::chrono::milliseconds keepalive_window;
    BackoffPolicy backoff;
};

// Runs connection attempts on its own thread, plus a keep-alive watchdog.
template <typename Frame> class StreamSupervisor {
  public:
    StreamSupervisor(StreamConnector& connector, StreamProtocol<Frame>& protocol,
                     FrameQueue<Frame>& queue, SupervisorTimings timings, RandomSource& random,
                     TelemetrySink* sink) noexcept
        : connector_{connector}, protocol_{protocol}, queue_{queue}, timings_{timings},
          random_{random}, sink_{sink}
    {}

    StreamSupervisor(const StreamSupervisor&) = delete;
    StreamSupervisor& operator=(const StreamSupervisor&) = delete;

    ~StreamSupervisor() { stop(); }

    // Starts the attempts. False (nothing started, nothing left the process)
    // if already running or a thread could not be created.
    bool start(SecretString target) noexcept
    {
        std::lock_guard control{control_mutex_};
        {
            std::lock_guard lock{state_mutex_};
            if (running_) {
                return false;
            }
        }
        join_threads();
        connector_.rearm();
        {
            std::lock_guard lock{state_mutex_};
            stop_ = false;
            running_ = true;
            target_ = std::move(target);
        }
        try {
            watchdog_ = std::thread{[this] { watch(); }};
        } catch (...) {
            std::lock_guard lock{state_mutex_};
            running_ = false;
            return false;
        }
        try {
            worker_ = std::thread{[this] { run(); }};
        } catch (...) {
            {
                std::lock_guard lock{state_mutex_};
                running_ = false;
                stop_ = true;
            }
            wake_.notify_all();
            join_threads();
            return false;
        }
        return true;
    }

    // Ends the current connection, if any, cancels further attempts, and
    // waits for both threads. The current generation gets its DISCONNECTED.
    void stop() noexcept
    {
        std::lock_guard control{control_mutex_};
        {
            std::lock_guard lock{state_mutex_};
            stop_ = true;
            if (link_ != nullptr) {
                link_->abort();
            }
        }
        connector_.cancel();
        wake_.notify_all();
        join_threads();
    }

    [[nodiscard]] bool running() const noexcept
    {
        std::lock_guard lock{state_mutex_};
        return running_;
    }

    [[nodiscard]] std::uint64_t keepalive_aborts() const noexcept
    {
        std::lock_guard lock{state_mutex_};
        return keepalive_aborts_;
    }

    // Client keep-alives sent (Engine.IO v3), over every connection.
    [[nodiscard]] std::uint64_t client_pings() const noexcept
    {
        std::lock_guard lock{state_mutex_};
        return client_pings_;
    }

  private:
    static constexpr std::chrono::seconds stable_link_reset{60};

    void join_threads() noexcept
    {
        if (worker_.joinable()) {
            worker_.join();
        }
        if (watchdog_.joinable()) {
            watchdog_.join();
        }
    }

    void report(std::string_view failure, std::uint64_t generation, std::uint32_t attempt,
                std::uint32_t os_error) noexcept
    {
        if (sink_ == nullptr) {
            return;
        }
        TelemetryRecord record;
        record.failure(failure).connection(generation).attempt(attempt);
        if (os_error != 0) {
            record.os_error(os_error);
        }
        sink_->record(record);
    }

    void run() noexcept
    {
        std::uint32_t attempt = 0;
        bool first = true;
        std::string message;
        for (;;) {
            if (!first) {
                ++attempt;
                const std::optional<std::chrono::milliseconds> delay =
                    backoff_delay(timings_.backoff, attempt, random_);
                if (!delay) {
                    break;  // Attempts exhausted: stay disconnected until open().
                }
                std::unique_lock lock{state_mutex_};
                if (wake_.wait_for(lock, *delay, [this] { return stop_; })) {
                    break;
                }
            }
            first = false;
            {
                std::lock_guard lock{state_mutex_};
                if (stop_) {
                    break;
                }
            }

            const std::uint64_t generation = queue_.begin_generation();
            protocol_.reset();
            std::uint32_t os_error = 0;
            std::unique_ptr<StreamLink> link = connector_.connect(target_.view(), os_error);
            if (!link) {
                queue_.close_generation(generation);
                report("CONNECT_FAILED", generation, attempt, os_error);
                continue;
            }
            {
                std::lock_guard lock{state_mutex_};
                if (stop_) {
                    link->abort();
                    queue_.close_generation(generation);
                    break;
                }
                link_ = link.get();
                last_activity_ = std::chrono::steady_clock::now();
                last_ping_ = last_activity_;
            }

            const auto link_up_at = std::chrono::steady_clock::now();
            FrameEmitter<Frame> out{queue_, generation};
            bool ok = protocol_.on_link_up(*link, out);
            LinkReceiveStatus status = LinkReceiveStatus::FAILED;
            while (ok) {
                LinkMessageKind kind = LinkMessageKind::TEXT;
                status = link->receive(message, kind);
                if (status != LinkReceiveStatus::MESSAGE) {
                    break;
                }
                {
                    std::lock_guard lock{state_mutex_};
                    last_activity_ = std::chrono::steady_clock::now();
                }
                ok = protocol_.on_message(*link, kind, message, out);
            }
            secure_wipe(message);
            {
                std::lock_guard lock{state_mutex_};
                link_ = nullptr;
            }
            link->abort();
            const std::uint32_t link_error = link->last_error();
            link.reset();
            queue_.close_generation(generation);
            report(status == LinkReceiveStatus::CLOSED ? "PEER_CLOSED" : "DISCONNECTED", generation,
                   attempt, link_error);
            // A link that stayed up a while starts the backoff over (LIVE-TR-020: the V6
            // feed runs all day; without this, five drops in a day would end it).
            if (std::chrono::steady_clock::now() - link_up_at >= stable_link_reset) {
                attempt = 0;
            }
        }
        {
            std::lock_guard lock{state_mutex_};
            running_ = false;
        }
        wake_.notify_all();
    }

    void watch() noexcept
    {
        using std::chrono::milliseconds;
        const milliseconds window = timings_.keepalive_window;
        milliseconds tick =
            std::clamp(milliseconds{window.count() / 4}, milliseconds{1}, milliseconds{250});
        std::unique_lock lock{state_mutex_};
        while (!stop_ && running_) {
            wake_.wait_for(lock, tick);
            if (link_ == nullptr) {
                continue;
            }
            const auto now = std::chrono::steady_clock::now();
            if (now - last_activity_ > window) {
                link_->abort();
                ++keepalive_aborts_;
                last_activity_ = now;
                continue;
            }
            // Client keep-alive (Engine.IO v3). The ping is sent under the
            // state lock, so it never overlaps a link change; a failed send
            // drops the connection like a silent one.
            if (const auto interval = protocol_.client_ping_interval()) {
                tick = std::min(tick, std::max(milliseconds{1}, *interval / 4));
                if (now - last_ping_ >= *interval) {
                    last_ping_ = now;
                    if (link_->send_text(protocol_.client_ping_text())) {
                        ++client_pings_;
                    } else {
                        link_->abort();
                    }
                }
            }
        }
    }

    StreamConnector& connector_;
    StreamProtocol<Frame>& protocol_;
    FrameQueue<Frame>& queue_;
    SupervisorTimings timings_;
    RandomSource& random_;
    TelemetrySink* sink_;

    std::mutex control_mutex_;  // Serializes start() and stop().
    mutable std::mutex state_mutex_;
    std::condition_variable wake_;
    bool stop_{false};
    bool running_{false};
    StreamLink* link_{nullptr};
    std::chrono::steady_clock::time_point last_activity_{};
    std::chrono::steady_clock::time_point last_ping_{};
    std::uint64_t keepalive_aborts_{0};
    std::uint64_t client_pings_{0};
    SecretString target_;

    std::thread worker_;
    std::thread watchdog_;
};

// The WinHTTP connector: a synchronous session, a TLS WebSocket upgrade per
// attempt, and the request policy of ADR-0005 H5. nullptr if the session
// cannot be set up.
std::unique_ptr<StreamConnector> make_winhttp_stream_connector(const StreamConfig& config,
                                                               std::uint32_t& os_error) noexcept;

}  // namespace detail

// Numeric values may be reported; never change or reuse them.
enum class EngineIoVersion : std::uint8_t {
    V3 = 3,
    V4 = 4,
};

std::string_view to_string(EngineIoVersion v) noexcept;

// Most attachments one binary event may carry, and the shortest and longest
// accepted Engine.IO v3 ping interval.
inline constexpr std::uint32_t max_socketio_attachments = 16;
inline constexpr std::chrono::milliseconds min_engine_io_ping_interval{100};
inline constexpr std::chrono::milliseconds max_engine_io_ping_interval{120000};

// Per-transport protocol choices (LIVE-TR-008). The defaults are the
// behaviour before LIVE-TR-008: Engine.IO v4, text events with string names
// only. A tool that needs another value takes it from its own required
// configuration key; nothing here replaces a missing key.
struct SocketIoOptions {
    EngineIoVersion engine_io{EngineIoVersion::V4};
    bool binary_events{false};

    friend bool operator==(const SocketIoOptions&, const SocketIoOptions&) = default;
};

// Engine.IO v3 or v4 / Socket.IO client protocol over one WebSocket.
class SocketIoProtocol final : public detail::StreamProtocol<trading_platform::adapters::SocketIoFrame> {
  public:
    using Frame = trading_platform::adapters::SocketIoFrame;

    SocketIoProtocol() = default;
    explicit SocketIoProtocol(SocketIoOptions options) noexcept : options_{options} {}

    // Stores the namespace and events of `subscription`. False if they are
    // not acceptable (see validate()).
    bool configure(const trading_platform::adapters::SocketIoSubscription& subscription) noexcept;

    // The namespace must be "/" or "/" followed by [A-Za-z0-9_-/]; at least
    // one event; each event 1..128 printable ASCII without '"' or '\'; each
    // parameter name a protocol identifier and each value printable ASCII
    // (at most 4096 bytes).
    static bool validate(const trading_platform::adapters::SocketIoSubscription& subscription) noexcept;

    void reset() noexcept override;
    bool on_link_up(detail::StreamLink& link, detail::FrameEmitter<Frame>& out) noexcept override;
    bool on_message(detail::StreamLink& link, detail::LinkMessageKind kind,
                    const std::string& message, detail::FrameEmitter<Frame>& out) noexcept override;
    // Engine.IO v3 only, once the server's open packet named its interval.
    [[nodiscard]] std::optional<std::chrono::milliseconds> client_ping_interval() const noexcept override;
    [[nodiscard]] std::string_view client_ping_text() const noexcept override { return "2"; }

    [[nodiscard]] const SocketIoOptions& options() const noexcept { return options_; }

  private:
    enum class State : std::uint8_t {
        AWAIT_OPEN = 0,
        AWAIT_CONNECT = 1,
        OPEN = 2,
    };

    bool on_open_packet(detail::StreamLink& link, std::string_view text);
    bool on_socket_packet(std::string_view packet, detail::FrameEmitter<Frame>& out);
    bool on_attachment(const std::string& message, detail::FrameEmitter<Frame>& out);
    bool subscribed(std::string_view name) const noexcept;

    SocketIoOptions options_{};
    State state_{State::AWAIT_OPEN};
    std::string namespace_{"/"};
    std::vector<std::string> events_;
    // The binary event being assembled: its name, payload, and attachments,
    // and how many attachments are still to come (0: none pending).
    Frame pending_{trading_platform::adapters::SocketIoFrameKind::EVENT, {}, {}, {}};
    std::uint32_t attachments_left_{0};
    bool pending_wanted_{false};
    // Engine.IO v3 ping interval in milliseconds (0: none yet). Written on
    // the supervisor thread, read on the watchdog thread.
    std::atomic<std::int64_t> ping_interval_ms_{0};
};

class WinWebSocketIoTransport final : public trading_platform::adapters::SocketIoTransportPort {
  public:
    using CreateResult = std::variant<std::unique_ptr<WinWebSocketIoTransport>, StartupError>;

    // Opens a synchronous WinHTTP session (no connection is made). The
    // limits and the wss scheme are checked again here.
    static CreateResult create(const StreamConfig& config, TelemetrySink* sink = nullptr) noexcept;
    static CreateResult create(const StreamConfig& config, SocketIoOptions options,
                               TelemetrySink* sink = nullptr) noexcept;

    // Same, with an injected connector and random source (offline tests).
    // The limits are not range-checked, so tests can use short windows.
    static std::unique_ptr<WinWebSocketIoTransport>
    create_with(const StreamConfig& config, std::unique_ptr<detail::StreamConnector> connector,
                std::unique_ptr<RandomSource> random, TelemetrySink* sink = nullptr) noexcept;
    static std::unique_ptr<WinWebSocketIoTransport>
    create_with(const StreamConfig& config, SocketIoOptions options,
                std::unique_ptr<detail::StreamConnector> connector,
                std::unique_ptr<RandomSource> random, TelemetrySink* sink = nullptr) noexcept;

    // Client keep-alives sent so far (Engine.IO v3; offline tests).
    [[nodiscard]] std::uint64_t client_pings() const noexcept;

    ~WinWebSocketIoTransport() override;
    WinWebSocketIoTransport(const WinWebSocketIoTransport&) = delete;
    WinWebSocketIoTransport& operator=(const WinWebSocketIoTransport&) = delete;

    [[nodiscard]] trading_platform::adapters::SocketIoOpenStatus
    open(const trading_platform::adapters::SocketIoSubscription& subscription) noexcept override;
    [[nodiscard]] std::optional<trading_platform::adapters::SocketIoFrame> poll() noexcept override;
    void close() noexcept override;

  private:
    struct Impl;
    explicit WinWebSocketIoTransport(std::unique_ptr<Impl> impl) noexcept;

    std::unique_ptr<Impl> impl_;
};

}  // namespace live_transport
