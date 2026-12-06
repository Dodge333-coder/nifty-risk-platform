#pragma once

// WinHTTP implementation of the core's HttpTransportPort (ADR-0005 H3-H6,
// H8, H10).
//
// send() is synchronous and bounded by the injected send window. It returns
// NOT_SENT only for a refusal before the request is handed to the network
// stack: the window is closed (shutdown), the target is not an absolute https
// URI of the injected base origin, the method, a header, or the body is
// invalid, or a WinHTTP handle or option could not be set up. The moment
// WinHttpSendRequest is called the request is handed off: every failure after
// that (timeout, reset, TLS or revocation failure, oversized response) is
// OUTCOME_UNKNOWN. No retry, no redirect, no automatic logon, no cookies.
//
// Send-window fencing: each request has its own RequestSlot. When the window
// closes before a response is complete, the slot is fenced, the request handle
// is closed, and anything WinHTTP delivers later for that request is
// discarded. A late response can only ever reach its own (fenced) slot, never
// a later call.
//
// TLS (H5): TLS 1.2 and 1.3 only; the system trust store with host name
// checks; revocation checking on and failing closed; no security flag that
// ignores a certificate error is ever set (verify_transport.ps1 step 5 scans
// for them). WinHTTP has no separate TLS handshake timeout: the
// handshake runs inside WinHTTP's send phase, so the injected handshake limit
// is applied as WinHTTP's send timeout, and the send window bounds the whole
// request.
//
// No offline test hands a request to the network stack: tests exercise the
// refusals, the pre-network checks, and RequestSlot only.

#include <live_transport/redaction.hpp>
#include <live_transport/transport_config.hpp>

#include <trading_platform/adapters/http_transport_port.hpp>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <variant>

namespace live_transport {

// Why send() refused a request before handing it to the network stack.
enum class RefusalReason : std::uint8_t {
    WINDOW_CLOSED = 0,
    INVALID_TARGET = 1,   // Not an absolute https URI (any other scheme included).
    ORIGIN_MISMATCH = 2,  // Not the injected base origin.
    INVALID_METHOD = 3,
    INVALID_OPERATION = 4,
    INVALID_HEADER = 5,  // Not a token name, or a value with a control or non-ASCII byte.
    BODY_TOO_LARGE = 6,
    SETUP_FAILED = 7,  // A WinHTTP handle or option before the send.
};

std::string_view to_string(RefusalReason v) noexcept;

// The pre-network checks of send(), in order. nullopt means the request may
// be handed to the network stack.
std::optional<RefusalReason> check_request(const trading_platform::adapters::HttpRequest& request,
                                           const Endpoint& base) noexcept;

// One request's result slot and fence. Thread-safe: WinHTTP's callback thread
// delivers, the sending thread waits.
class RequestSlot {
  public:
    enum class State : std::uint8_t {
        PENDING = 0,
        RESPONDED = 1,
        FAILED = 2,
        FENCED = 3,
    };

    // The first of deliver(), fail(), and fence() wins; later calls return
    // false and change nothing (a late response is discarded).
    bool deliver(trading_platform::adapters::HttpResponse response) noexcept;
    bool fail(std::uint32_t os_error) noexcept;
    bool fence() noexcept;

    // Waits until the slot is resolved or `deadline` passes; at the deadline
    // the slot is fenced. Returns the final state.
    State wait_until(std::chrono::steady_clock::time_point deadline) noexcept;

    [[nodiscard]] State state() const noexcept;
    [[nodiscard]] std::uint32_t os_error() const noexcept;

    // Moves the response out. Only valid in state RESPONDED.
    std::optional<trading_platform::adapters::HttpResponse> take_response() noexcept;

  private:
    mutable std::mutex mutex_;
    std::condition_variable resolved_;
    State state_{State::PENDING};
    std::uint32_t os_error_{0};
    std::optional<trading_platform::adapters::HttpResponse> response_;
};

class WinHttpRestTransport final : public trading_platform::adapters::HttpTransportPort {
  public:
    using CreateResult = std::variant<std::unique_ptr<WinHttpRestTransport>, StartupError>;

    // Opens an asynchronous WinHTTP session (no connection is made). The
    // limits are checked again here; out of range fails closed.
    static CreateResult create(const RestConfig& config, TelemetrySink* sink = nullptr) noexcept;

    ~WinHttpRestTransport() override;
    WinHttpRestTransport(const WinHttpRestTransport&) = delete;
    WinHttpRestTransport& operator=(const WinHttpRestTransport&) = delete;

    [[nodiscard]] trading_platform::adapters::HttpResult
    send(const trading_platform::adapters::HttpRequest& request) noexcept override;

    // Closes the window for good: every later send() is NOT_SENT. Requests in
    // flight are fenced.
    void shutdown() noexcept;

  private:
    struct Impl;
    explicit WinHttpRestTransport(std::unique_ptr<Impl> impl) noexcept;

    std::unique_ptr<Impl> impl_;
};

namespace detail {

// Shared WinHTTP set-up for every harness transport. Handles are passed as
// void* so that no Windows header leaks into these headers.

struct SessionTimeouts {
    std::chrono::milliseconds resolve;
    std::chrono::milliseconds connect;
    std::chrono::milliseconds send;
    std::chrono::milliseconds receive;
};

// Opens a WinHTTP session: no proxy discovery (no proxy, or the injected
// one), TLS 1.2 and 1.3 only, the given timeouts. nullptr on failure, with
// the OS error code in `os_error`.
void* open_session(const std::optional<ProxySetting>& proxy, bool async,
                   const SessionTimeouts& timeouts, std::uint32_t& os_error) noexcept;

// Applies the request policy of ADR-0005 H5: no redirects, no automatic
// logon, no cookies, no automatic authentication, revocation checking on.
bool apply_request_policy(void* request, std::uint32_t& os_error) noexcept;

void close_handle(void* handle) noexcept;

// ASCII to UTF-16 (callers have checked the input is ASCII).
std::wstring widen_ascii(std::string_view s);

}  // namespace detail

}  // namespace live_transport
