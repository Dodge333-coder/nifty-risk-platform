#pragma once

// WinHTTP WebSocket implementation of the core's DhanFeedTransportPort
// (ADR-0005 H3-H10; ADR-0004 E2-A1: the transport owns the subscription
// request and the connection authentication).
//
// Every piece of venue vocabulary is injected (transport_config.hpp,
// DhanVocabulary): the authentication query parameter names, the request
// code of each feed mode, the subscription message field names, the security
// id format, the batch size, and the exchange segment names. None of it is
// confirmed by the broker (open questions Q01-Q20), so none of it is written
// in this repository.
//
// Authentication: the client id and access token are opaque Credentials,
// placed only in the request target's query, which is held in a SecretString
// and wiped after use. They are never logged (H10).
//
// Frames: CONNECTED once the subscription messages are sent; one PACKET per
// binary message, byte for byte; DISCONNECTED per connection attempt. A text
// message is not part of the feed and drops the connection (fail closed).
// WinHTTP answers the server's WebSocket pings itself and does not surface
// them, so this transport emits no HEARTBEAT; liveness is any received
// message within the keep-alive window (recorded in the handoff).

#include <live_transport/credential.hpp>
#include <live_transport/transport_config.hpp>
#include <live_transport/win_websocket_io_transport.hpp>

#include <trading_platform/adapters/dhan_feed_transport_port.hpp>

#include <memory>
#include <optional>
#include <span>
#include <string>
#include <variant>
#include <vector>

namespace live_transport {

class DhanFeedProtocol final
    : public detail::StreamProtocol<trading_platform::adapters::DhanFeedFrame> {
  public:
    using Frame = trading_platform::adapters::DhanFeedFrame;

    explicit DhanFeedProtocol(DhanVocabulary vocabulary) noexcept;

    // The subscription messages for `subscription`, at most batch_max
    // instruments each, or nullopt if it cannot be encoded (no instrument, an
    // unknown mode or segment, a negative security id).
    [[nodiscard]] std::optional<std::vector<std::string>>
    encode(const trading_platform::adapters::DhanFeedSubscription& subscription) const noexcept;

    // Stores the encoded messages. False if encode() fails.
    bool configure(const trading_platform::adapters::DhanFeedSubscription& subscription) noexcept;

    // Several subscriptions (different modes) on one connection, sent in order (V6,
    // LIVE-TR-020: the index in TICKER mode next to options in FULL mode). False if
    // the list is empty or any one cannot be encoded.
    bool configure(std::span<const trading_platform::adapters::DhanFeedSubscription> subscriptions) noexcept;

    [[nodiscard]] const DhanVocabulary& vocabulary() const noexcept { return vocabulary_; }

    void reset() noexcept override;
    bool on_link_up(detail::StreamLink& link, detail::FrameEmitter<Frame>& out) noexcept override;
    bool on_message(detail::StreamLink& link, detail::LinkMessageKind kind,
                    const std::string& message, detail::FrameEmitter<Frame>& out) noexcept override;

  private:
    DhanVocabulary vocabulary_;
    std::vector<std::string> messages_;
};

class WinDhanFeedTransport final : public trading_platform::adapters::DhanFeedTransportPort {
  public:
    struct Credentials {
        Credential client_id;
        Credential access_token;
    };

    using CreateResult = std::variant<std::unique_ptr<WinDhanFeedTransport>, StartupError>;

    // Opens a synchronous WinHTTP session (no connection is made). The
    // limits and the wss scheme are checked again here.
    static CreateResult create(const StreamConfig& config, DhanVocabulary vocabulary,
                               Credentials credentials, TelemetrySink* sink = nullptr) noexcept;

    // Same, with an injected connector and random source (offline tests).
    // The limits are not range-checked, so tests can use short windows.
    static std::unique_ptr<WinDhanFeedTransport>
    create_with(const StreamConfig& config, DhanVocabulary vocabulary, Credentials credentials,
                std::unique_ptr<detail::StreamConnector> connector,
                std::unique_ptr<RandomSource> random, TelemetrySink* sink = nullptr) noexcept;

    ~WinDhanFeedTransport() override;
    WinDhanFeedTransport(const WinDhanFeedTransport&) = delete;
    WinDhanFeedTransport& operator=(const WinDhanFeedTransport&) = delete;

    [[nodiscard]] trading_platform::adapters::DhanFeedOpenStatus
    open(const trading_platform::adapters::DhanFeedSubscription& subscription) noexcept override;
    // Same, with several subscriptions on the one connection (configure() above).
    [[nodiscard]] trading_platform::adapters::DhanFeedOpenStatus
    open_many(std::span<const trading_platform::adapters::DhanFeedSubscription> subscriptions) noexcept;
    [[nodiscard]] std::optional<trading_platform::adapters::DhanFeedFrame> poll() noexcept override;
    void close() noexcept override;

  private:
    struct Impl;
    explicit WinDhanFeedTransport(std::unique_ptr<Impl> impl) noexcept;

    // Composes the authenticated request target.
    std::optional<SecretString> compose_target() const noexcept;

    std::unique_ptr<Impl> impl_;
};

// The credential variable names of the core's broker-adapter spec section 7.
inline constexpr std::string_view dhan_client_id_variable = "DHAN_CLIENT_ID";
inline constexpr std::string_view dhan_access_token_variable = "DHAN_ACCESS_TOKEN";

// Reads both variables from the process environment and removes them
// (credential.hpp). Reading a real credential is a Human-only action; no
// offline test calls this.
std::variant<WinDhanFeedTransport::Credentials, CredentialLoadError>
take_dhan_credentials_from_environment() noexcept;

}  // namespace live_transport
