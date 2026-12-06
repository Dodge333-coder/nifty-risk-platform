#pragma once

// Run-time configuration of the harness transports (ADR-0005 H6, H7, H8;
// spec sections 6.1 and 6.2).
//
// Every endpoint, limit, and protocol vocabulary item comes from the command
// line or the process environment at start-up and is validated here. A
// missing, empty, malformed, or out-of-range value fails closed before any
// connection (H6, H8). The recommended values of spec section 6.2 are
// recorded for operators only; they are never applied in place of a missing
// value.
//
// No broker host name, endpoint path, address, or wire constant is written
// here: the DhanHQ feed vocabulary is injected too (LIVE-TR-001 Gate 0
// ruling), because none of it has been confirmed by the broker.
//
// Nothing here throws.

#include <live_transport/endpoint.hpp>

#include <array>
#include <chrono>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace live_transport {

// ---------------------------------------------------------------------------
// Limits (spec section 6.2)
// ---------------------------------------------------------------------------

enum class LimitId : std::uint8_t {
    HTTP_SEND_WINDOW_MS = 0,
    CONNECT_TIMEOUT_MS = 1,
    RESOLVE_TIMEOUT_MS = 2,
    TLS_HANDSHAKE_TIMEOUT_MS = 3,
    RECEIVE_TIMEOUT_MS = 4,  // Upper bound is the send window (checked in pairs).
    KEEPALIVE_WINDOW_MS = 5,
    RECONNECT_BASE_MS = 6,
    RECONNECT_CAP_MS = 7,  // Lower bound is the base delay (checked in pairs).
    RECONNECT_ATTEMPTS = 8,
    RECEIVE_QUEUE_FRAMES = 9,
};

struct LimitSpec {
    LimitId id;
    std::string_view key;
    std::uint32_t recommended;
    std::uint32_t min;
    std::uint32_t max;
};

inline constexpr std::array<LimitSpec, 10> limit_specs{{
    {LimitId::HTTP_SEND_WINDOW_MS, "LT_HTTP_SEND_WINDOW_MS", 500, 100, 5000},
    {LimitId::CONNECT_TIMEOUT_MS, "LT_CONNECT_TIMEOUT_MS", 1000, 100, 3000},
    {LimitId::RESOLVE_TIMEOUT_MS, "LT_RESOLVE_TIMEOUT_MS", 1000, 100, 3000},
    {LimitId::TLS_HANDSHAKE_TIMEOUT_MS, "LT_TLS_HANDSHAKE_TIMEOUT_MS", 1000, 100, 3000},
    {LimitId::RECEIVE_TIMEOUT_MS, "LT_RECEIVE_TIMEOUT_MS", 500, 100, 5000},
    {LimitId::KEEPALIVE_WINDOW_MS, "LT_KEEPALIVE_WINDOW_MS", 25000, 5000, 60000},
    {LimitId::RECONNECT_BASE_MS, "LT_RECONNECT_BASE_MS", 250, 100, 1000},
    {LimitId::RECONNECT_CAP_MS, "LT_RECONNECT_CAP_MS", 5000, 100, 5000},
    {LimitId::RECONNECT_ATTEMPTS, "LT_RECONNECT_ATTEMPTS", 5, 1, 5},
    {LimitId::RECEIVE_QUEUE_FRAMES, "LT_RECEIVE_QUEUE_FRAMES", 4096, 256, 65536},
}};

const LimitSpec& limit_spec(LimitId id) noexcept;

// Fixed ceilings that are not run-time configuration (proposed in
// LIVE-TR-001; confirmed or changed in review).
inline constexpr std::size_t max_response_body_bytes = 8U * 1024U * 1024U;
inline constexpr std::size_t max_request_body_bytes = 1U * 1024U * 1024U;
inline constexpr std::size_t max_stream_message_bytes = 1U * 1024U * 1024U;

struct RestLimits {
    std::chrono::milliseconds send_window;
    std::chrono::milliseconds connect;
    std::chrono::milliseconds resolve;
    std::chrono::milliseconds tls_handshake;
    std::chrono::milliseconds receive;
};

struct StreamLimits {
    std::chrono::milliseconds connect;
    std::chrono::milliseconds resolve;
    std::chrono::milliseconds tls_handshake;
    std::chrono::milliseconds keepalive_window;
    std::chrono::milliseconds reconnect_base;
    std::chrono::milliseconds reconnect_cap;
    std::uint32_t reconnect_attempts;
    std::uint32_t receive_queue_frames;
};

bool limits_valid(const RestLimits& limits) noexcept;
bool limits_valid(const StreamLimits& limits) noexcept;

// ---------------------------------------------------------------------------
// Sources
// ---------------------------------------------------------------------------

class ConfigSource {
  public:
    virtual ~ConfigSource() = default;
    // The value for `key`, or nullopt if absent.
    [[nodiscard]] virtual std::optional<std::string> get(std::string_view key) const noexcept = 0;

  protected:
    ConfigSource() = default;
    ConfigSource(const ConfigSource&) = default;
    ConfigSource& operator=(const ConfigSource&) = default;
};

// Explicit key/value pairs (tests, or a parsed command line).
class MapConfigSource final : public ConfigSource {
  public:
    void set(std::string key, std::string value);
    [[nodiscard]] std::optional<std::string> get(std::string_view key) const noexcept override;

  private:
    std::map<std::string, std::string, std::less<>> values_;
};

// The process environment. Reads only keys that start with "LT_"; credential
// variables are never read through a ConfigSource (see credential.hpp).
class EnvironmentConfigSource final : public ConfigSource {
  public:
    [[nodiscard]] std::optional<std::string> get(std::string_view key) const noexcept override;
};

// `first` wins over `second` (command line over environment).
class LayeredConfigSource final : public ConfigSource {
  public:
    LayeredConfigSource(const ConfigSource& first, const ConfigSource& second) noexcept
        : first_{first}, second_{second}
    {}
    [[nodiscard]] std::optional<std::string> get(std::string_view key) const noexcept override;

  private:
    const ConfigSource& first_;
    const ConfigSource& second_;
};

// Parses `--LT_KEY=value` arguments. Any other form, a key that does not start
// with "LT_", or a repeated key refuses the whole command line.
std::optional<MapConfigSource> parse_command_line(std::span<const std::string_view> args) noexcept;

// ---------------------------------------------------------------------------
// Errors
// ---------------------------------------------------------------------------

enum class ConfigErrorKind : std::uint8_t {
    MISSING = 0,
    NOT_A_NUMBER = 1,
    OUT_OF_RANGE = 2,
    INVALID_VALUE = 3,
    OUT_OF_MEMORY = 4,
};

std::string_view to_string(ConfigErrorKind v) noexcept;

// Names the key, never the value (a value may be sensitive).
struct ConfigError {
    ConfigErrorKind kind;
    std::string key;

    friend bool operator==(const ConfigError&, const ConfigError&) = default;
};

// Transport start-up failure (session or option setup). Numeric OS code only
// (ADR-0005 H10).
enum class StartupErrorKind : std::uint8_t {
    INVALID_CONFIGURATION = 0,
    SESSION_FAILED = 1,
    OPTION_FAILED = 2,
    OUT_OF_MEMORY = 3,
};

std::string_view to_string(StartupErrorKind v) noexcept;

struct StartupError {
    StartupErrorKind kind;
    std::uint32_t os_error;
};

// ---------------------------------------------------------------------------
// Transport configurations
// ---------------------------------------------------------------------------

inline constexpr std::string_view key_rest_base_uri = "LT_REST_BASE_URI";
inline constexpr std::string_view key_socketio_uri = "LT_SOCKETIO_URI";
inline constexpr std::string_view key_dhan_feed_uri = "LT_DHAN_FEED_URI";
inline constexpr std::string_view key_proxy = "LT_PROXY";

// An explicitly injected proxy (no proxy discovery; ADR-0005 H5).
struct ProxySetting {
    std::string host;
    std::uint16_t port;

    friend bool operator==(const ProxySetting&, const ProxySetting&) = default;
};

struct RestConfig {
    Endpoint base;
    std::optional<ProxySetting> proxy;
    RestLimits limits;
};

struct StreamConfig {
    Endpoint uri;
    std::optional<ProxySetting> proxy;
    StreamLimits limits;
};

std::variant<RestConfig, ConfigError> load_rest_config(const ConfigSource& source) noexcept;

// `uri_key` is key_socketio_uri or key_dhan_feed_uri.
std::variant<StreamConfig, ConfigError> load_stream_config(const ConfigSource& source,
                                                           std::string_view uri_key) noexcept;

// ---------------------------------------------------------------------------
// DhanHQ feed vocabulary (injected; unconfirmed by the broker)
// ---------------------------------------------------------------------------

enum class SecurityIdFormat : std::uint8_t {
    STRING = 0,
    NUMBER = 1,
};

struct DhanVocabulary {
    std::string auth_token_parameter;   // Query parameter name for the access token.
    std::string auth_client_parameter;  // Query parameter name for the client id.
    std::uint8_t code_ticker;
    std::uint8_t code_quote;
    std::uint8_t code_full;
    std::string field_request_code;
    std::string field_instrument_count;
    std::string field_instrument_list;
    std::string field_exchange_segment;
    std::string field_security_id;
    SecurityIdFormat security_id_format;
    std::uint32_t batch_max;  // Instruments per subscription message.
    std::map<std::uint8_t, std::string> segment_names;
};

inline constexpr std::string_view key_dhan_auth_token_parameter = "LT_DHAN_AUTH_TOKEN_PARAM";
inline constexpr std::string_view key_dhan_auth_client_parameter = "LT_DHAN_AUTH_CLIENT_PARAM";
inline constexpr std::string_view key_dhan_code_ticker = "LT_DHAN_CODE_TICKER";
inline constexpr std::string_view key_dhan_code_quote = "LT_DHAN_CODE_QUOTE";
inline constexpr std::string_view key_dhan_code_full = "LT_DHAN_CODE_FULL";
inline constexpr std::string_view key_dhan_field_request_code = "LT_DHAN_FIELD_REQUEST_CODE";
inline constexpr std::string_view key_dhan_field_instrument_count = "LT_DHAN_FIELD_INSTRUMENT_COUNT";
inline constexpr std::string_view key_dhan_field_instrument_list = "LT_DHAN_FIELD_INSTRUMENT_LIST";
inline constexpr std::string_view key_dhan_field_exchange_segment = "LT_DHAN_FIELD_EXCHANGE_SEGMENT";
inline constexpr std::string_view key_dhan_field_security_id = "LT_DHAN_FIELD_SECURITY_ID";
inline constexpr std::string_view key_dhan_security_id_format = "LT_DHAN_SECURITY_ID_FORMAT";
inline constexpr std::string_view key_dhan_batch_max = "LT_DHAN_BATCH_MAX";
inline constexpr std::string_view key_dhan_segments = "LT_DHAN_SEGMENTS";

// A protocol identifier: 1 to 64 of [A-Za-z0-9_].
bool is_protocol_identifier(std::string_view s) noexcept;

std::variant<DhanVocabulary, ConfigError> load_dhan_vocabulary(const ConfigSource& source) noexcept;

}  // namespace live_transport
