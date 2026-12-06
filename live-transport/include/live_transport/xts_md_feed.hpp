#pragma once

// Read-only XTS market-data feed session (LIVE-TR-008; core ADR-0004
// Addendum 2, ADR-0005 H3-H10).
//
// The logic behind the live_xts_md_feed binary, kept in the harness library
// so that the offline tests can drive every part of it without a socket. The
// binary (tools/live_xts_md_feed.cpp) only wires the production transports,
// the process environment, and the standard streams into run_xts_md_cli().
//
// Guard: nothing is read from the environment and no transport is created
// unless the command line carries both --execute-feed and a valid --auth-id.
// Without them the tool prints its usage and exits with xts_md_exit_refused.
// Running it against a real endpoint is not authorized by LIVE-TR-008: the
// first real market-data session is the TPLAT-088 run gate (Q21 confirmed by
// the broker, its own review, the Human Owner running it).
//
// Steps, market data only (there is no order vocabulary and no order path):
//   1. LOGIN: POST to the injected login path; the session token and the user
//      id are read from injected JSON paths into Credentials.
//   2. CONNECT: open the Socket.IO stream (Engine.IO version, namespace, and
//      event names injected; binary events on) with the token, the user id,
//      and the injected static parameters; wait for CONNECTED.
//   3. SUBSCRIBE: one POST to the injected subscription path per message
//      code, with the injected instruments, the token in the injected header.
//   4. STREAM: count frames for the injected duration, then close the stream.
//   5. UNSUBSCRIBE: one PUT per code that was subscribed.
//   6. LOGOUT: DELETE the injected logout path.
// After a successful LOGIN, LOGOUT always runs; after a SUBSCRIBE that
// succeeded for a code, its UNSUBSCRIBE always runs.
//
// Every host, path, field name, header name, parameter name, and protocol
// value is injected at run time; none is written in this repository (ADR-0005
// H8). The session body and every token copy are wiped after use; response
// bodies are wiped once read (H9). Attachments are counted, never decoded or
// written: decoding belongs to the core's market-data adapter (TPLAT-085).
//
// Output (H10): one line per step and one summary line, holding only step
// names, results, HTTP status codes, latencies in milliseconds, message-code
// counts, and frame, attachment, and byte counts. No credential, token, user
// id, auth id, instrument, URI, path, event name, or payload is printed;
// refusals name a flag or a key, never a value.
//
// Nothing here throws.

#include <live_transport/credential.hpp>
#include <live_transport/handshake_drill.hpp>
#include <live_transport/transport_config.hpp>
#include <live_transport/win_websocket_io_transport.hpp>

#include <trading_platform/adapters/http_transport_port.hpp>
#include <trading_platform/adapters/socketio_transport_port.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace live_transport {

// ---------------------------------------------------------------------------
// Command line
// ---------------------------------------------------------------------------

inline constexpr std::string_view flag_execute_feed = "--execute-feed";
inline constexpr std::string_view flag_xmd_auth_id = "--auth-id";
inline constexpr std::string_view flag_xmd_rest_base_uri = "--rest-base-uri";
inline constexpr std::string_view flag_xmd_login_path = "--login-path";
inline constexpr std::string_view flag_xmd_subscription_path = "--subscription-path";
inline constexpr std::string_view flag_xmd_logout_path = "--logout-path";
inline constexpr std::string_view flag_xmd_socket_uri = "--socket-uri";
inline constexpr std::string_view flag_xmd_instruments = "--instruments";
inline constexpr std::string_view flag_xmd_codes = "--codes";
inline constexpr std::string_view flag_xmd_duration_ms = "--duration-ms";
inline constexpr std::string_view flag_xmd_connect_timeout_ms = "--connect-timeout-ms";

inline constexpr std::size_t max_xmd_instruments = 200;
inline constexpr std::size_t max_xmd_codes = 8;
inline constexpr std::chrono::milliseconds default_xmd_duration{60000};
inline constexpr std::chrono::milliseconds min_xmd_duration{1000};
inline constexpr std::chrono::milliseconds max_xmd_duration{3600000};
inline constexpr std::chrono::milliseconds default_xmd_connect_timeout{10000};
inline constexpr std::chrono::milliseconds min_xmd_connect_timeout{100};
inline constexpr std::chrono::milliseconds max_xmd_connect_timeout{60000};

struct XtsMdInstrument {
    std::uint32_t segment;     // 0..255
    std::uint64_t instrument;  // 0..2^53-1 (exact as a JSON number)

    friend bool operator==(const XtsMdInstrument&, const XtsMdInstrument&) = default;
};

struct XtsMdOptions {
    bool execute{false};
    std::optional<std::string> auth_id;
    std::optional<std::string> rest_base_uri;
    std::optional<std::string> login_path;
    std::optional<std::string> subscription_path;
    std::optional<std::string> logout_path;
    std::optional<std::string> socket_uri;
    std::vector<XtsMdInstrument> instruments;
    std::vector<std::uint16_t> codes;
    std::chrono::milliseconds duration{default_xmd_duration};
    std::chrono::milliseconds connect_timeout{default_xmd_connect_timeout};
    // The --LT_KEY=value arguments, plus the two URIs under key_rest_base_uri
    // and key_socketio_uri. Takes precedence over the environment.
    MapConfigSource config;
};

// Parses the arguments after the program name. Flags take the form
// --flag=value (--execute-feed takes none); --LT_KEY=value passes a harness
// configuration key through (not LT_REST_BASE_URI or LT_SOCKETIO_URI, which
// have their own flags). Checks each value's form and that every required
// flag is present, not the guard. Reuses DrillArgError and DrillArgFailure
// (NOTHING_TO_DO is not used; a missing required flag is INCOMPLETE).
std::variant<XtsMdOptions, DrillArgFailure>
parse_xts_md_arguments(std::span<const std::string_view> args) noexcept;

// segment:instrument[,segment:instrument...]; 1..max_xmd_instruments, no
// instrument twice.
std::optional<std::vector<XtsMdInstrument>> parse_xts_md_instruments(std::string_view text) noexcept;

// code[,code...]; each 1..65535; 1..max_xmd_codes, no code twice.
std::optional<std::vector<std::uint16_t>> parse_xts_md_codes(std::string_view text) noexcept;

// nullopt only if both --execute-feed and --auth-id were given.
std::optional<DrillGuardRefusal> check_xts_md_guard(const XtsMdOptions& options) noexcept;

// ---------------------------------------------------------------------------
// Vocabulary (injected; unconfirmed by the broker)
// ---------------------------------------------------------------------------

inline constexpr std::string_view key_xmd_app_key_field = "LT_XMD_APP_KEY_FIELD";
inline constexpr std::string_view key_xmd_secret_field = "LT_XMD_SECRET_FIELD";
inline constexpr std::string_view key_xmd_session_static_fields = "LT_XMD_SESSION_STATIC_FIELDS";
inline constexpr std::string_view key_xmd_token_path = "LT_XMD_TOKEN_PATH";
inline constexpr std::string_view key_xmd_user_path = "LT_XMD_USER_PATH";
inline constexpr std::string_view key_xmd_auth_header = "LT_XMD_AUTH_HEADER";
inline constexpr std::string_view key_xmd_instruments_field = "LT_XMD_INSTRUMENTS_FIELD";
inline constexpr std::string_view key_xmd_segment_field = "LT_XMD_SEGMENT_FIELD";
inline constexpr std::string_view key_xmd_instrument_field = "LT_XMD_INSTRUMENT_FIELD";
inline constexpr std::string_view key_xmd_code_field = "LT_XMD_CODE_FIELD";
inline constexpr std::string_view key_xmd_socket_token_param = "LT_XMD_SOCKET_TOKEN_PARAM";
inline constexpr std::string_view key_xmd_socket_user_param = "LT_XMD_SOCKET_USER_PARAM";
inline constexpr std::string_view key_xmd_socket_static_params = "LT_XMD_SOCKET_STATIC_PARAMS";
inline constexpr std::string_view key_xmd_namespace = "LT_XMD_NAMESPACE";
inline constexpr std::string_view key_xmd_events = "LT_XMD_EVENTS";
inline constexpr std::string_view key_xmd_engine_io = "LT_XMD_ENGINE_IO";

inline constexpr std::size_t max_xmd_events = 16;
inline constexpr std::size_t max_xmd_static_params = 8;

struct XtsMdVocabulary {
    // Session: body member names and static members, token and user-id
    // paths, and the token header (as in DrillRestVocabulary; orders path
    // unused).
    DrillRestVocabulary session;
    std::vector<std::string> user_path;
    // Subscription body: {"<instruments>":[{"<segment>":n,"<instrument>":n},
    // ...],"<code>":n}.
    std::string instruments_field;
    std::string segment_field;
    std::string instrument_field;
    std::string code_field;
    // Stream connection parameters: names of the token and user-id
    // parameters, and further "name:value" parameters (both protocol
    // identifiers); optional.
    std::string socket_token_param;
    std::string socket_user_param;
    std::vector<std::pair<std::string, std::string>> socket_static_params;
    // Stream: namespace ("/" or "/name"), event names (comma list; each
    // 1..64 of [A-Za-z0-9_-], numeric names allowed), Engine.IO version (3 or
    // 4).
    std::string namespace_name;
    std::vector<std::string> events;
    EngineIoVersion engine_io{EngineIoVersion::V4};
};

std::variant<XtsMdVocabulary, ConfigError> load_xts_md_vocabulary(const ConfigSource& source) noexcept;

// ---------------------------------------------------------------------------
// Credentials (Human-only; no offline test reads a real one)
// ---------------------------------------------------------------------------

// The variables of the read-only market-data probe launcher (2026-10-06).
inline constexpr DrillCredentialNames xts_md_credential_names{"XTS_MD_APP_KEY", "XTS_MD_SECRET",
                                                              "", ""};

// ---------------------------------------------------------------------------
// Report (H10 allow-list)
// ---------------------------------------------------------------------------

// Numeric values may be reported; never change or reuse them.
enum class XtsMdStep : std::uint8_t {
    LOGIN = 0,
    CONNECT = 1,
    SUBSCRIBE = 2,
    STREAM = 3,
    UNSUBSCRIBE = 4,
    LOGOUT = 5,
};

std::string_view to_string(XtsMdStep v) noexcept;

struct XtsMdStreamCounts {
    std::uint64_t connected{0};
    std::uint64_t events{0};
    std::uint64_t events_with_attachments{0};
    std::uint64_t attachments{0};
    std::uint64_t attachment_bytes{0};
    std::uint64_t heartbeats{0};
    std::uint64_t disconnects{0};

    friend bool operator==(const XtsMdStreamCounts&, const XtsMdStreamCounts&) = default;
};

struct XtsMdStepReport {
    XtsMdStep step;
    DrillStepResult result;
    std::optional<DrillError> error;
    // The last HTTP status (per-code steps: the first failing one, else the
    // last), the total latency, and how many codes passed of those tried.
    std::optional<std::uint16_t> http_status;
    std::optional<std::chrono::milliseconds> latency;
    std::optional<std::uint32_t> codes_ok;
    std::optional<std::uint32_t> codes_tried;
    std::optional<XtsMdStreamCounts> stream;

    // "xts_md step=<name> result=<result> [field=value ...]" in a fixed order.
    [[nodiscard]] std::string render() const;
};

struct XtsMdReport {
    std::vector<XtsMdStepReport> steps;

    // True if every step ran and passed.
    [[nodiscard]] bool passed() const noexcept;
    // "xts_md summary=<PASS|FAIL> steps=<n> failed=<n> skipped=<n>".
    [[nodiscard]] std::string render_summary() const;
};

// ---------------------------------------------------------------------------
// Session
// ---------------------------------------------------------------------------

struct XtsMdPlan {
    std::string login_target;         // Base URI + login path.
    std::string subscription_target;  // Base URI + subscription path.
    std::string logout_target;        // Base URI + logout path.
    XtsMdVocabulary vocabulary;
    std::vector<XtsMdInstrument> instruments;
    std::vector<std::uint16_t> codes;
    std::chrono::milliseconds duration;
    std::chrono::milliseconds connect_timeout;
};

// Transport operation keys (telemetry; not wire values).
inline constexpr std::string_view xmd_operation_login = "xmd_login";
inline constexpr std::string_view xmd_operation_subscribe = "xmd_subscribe";
inline constexpr std::string_view xmd_operation_unsubscribe = "xmd_unsubscribe";
inline constexpr std::string_view xmd_operation_logout = "xmd_logout";

class XtsMdFeed {
  public:
    // Runs the six steps in order (section above). `stream` must be a
    // transport created with the vocabulary's Engine.IO version and binary
    // events on.
    static XtsMdReport run(const XtsMdPlan& plan, trading_platform::adapters::HttpTransportPort& rest,
                           const DrillRestCredentials& credentials,
                           trading_platform::adapters::SocketIoTransportPort& stream,
                           DrillClock& clock) noexcept;

    // {"<instruments>":[{"<segment>":s,"<instrument>":i},...],"<code>":c}.
    static std::string compose_subscription_body(const XtsMdVocabulary& vocabulary,
                                                 std::span<const XtsMdInstrument> instruments,
                                                 std::uint16_t code);

    // The stream subscription: namespace, events, and the token, user-id,
    // and static parameters. The caller wipes the parameter values.
    static std::optional<trading_platform::adapters::SocketIoSubscription>
    compose_stream_subscription(const XtsMdVocabulary& vocabulary, const Credential& token,
                                const Credential& user) noexcept;

  private:
    static XtsMdStepReport login(const XtsMdPlan& plan,
                                 trading_platform::adapters::HttpTransportPort& rest,
                                 const DrillRestCredentials& credentials, DrillClock& clock,
                                 std::optional<Credential>& token,
                                 std::optional<Credential>& user) noexcept;
    static XtsMdStepReport connect(const XtsMdPlan& plan,
                                   trading_platform::adapters::SocketIoTransportPort& stream,
                                   const Credential& token, const Credential& user,
                                   DrillClock& clock, XtsMdStreamCounts& counts) noexcept;
    static XtsMdStepReport subscription(XtsMdStep step, const XtsMdPlan& plan,
                                        trading_platform::adapters::HttpTransportPort& rest,
                                        const Credential& token,
                                        std::span<const std::uint16_t> codes, DrillClock& clock,
                                        std::vector<std::uint16_t>& succeeded) noexcept;
    static XtsMdStepReport stream_for(const XtsMdPlan& plan,
                                      trading_platform::adapters::SocketIoTransportPort& stream,
                                      DrillClock& clock, XtsMdStreamCounts& counts) noexcept;
    static XtsMdStepReport logout(const XtsMdPlan& plan,
                                  trading_platform::adapters::HttpTransportPort& rest,
                                  const Credential& token, DrillClock& clock) noexcept;
};

// ---------------------------------------------------------------------------
// Command-line driver
// ---------------------------------------------------------------------------

inline constexpr int xts_md_exit_pass = 0;
inline constexpr int xts_md_exit_step_failed = 1;
inline constexpr int xts_md_exit_refused = 2;       // Usage, guard, or argument refusal.
inline constexpr int xts_md_exit_setup_failed = 3;  // Configuration, credential, or start-up.

// Everything the driver touches outside its own memory. The binary supplies
// the process environment and the WinHTTP transports; tests supply fakes.
class XtsMdEnvironment {
  public:
    virtual ~XtsMdEnvironment() = default;
    // LT_ keys from the process environment (below the command line).
    [[nodiscard]] virtual const ConfigSource& configuration() noexcept = 0;
    virtual std::variant<DrillRestCredentials, DrillCredentialFailure> take_credentials() noexcept = 0;
    virtual std::variant<std::unique_ptr<trading_platform::adapters::HttpTransportPort>, StartupError>
    make_rest_transport(const RestConfig& config) noexcept = 0;
    virtual std::variant<std::unique_ptr<trading_platform::adapters::SocketIoTransportPort>,
                         StartupError>
    make_stream_transport(const StreamConfig& config, SocketIoOptions options) noexcept = 0;
    virtual DrillClock& clock() noexcept = 0;
    virtual void out(std::string_view line) noexcept = 0;  // Report lines.
    virtual void err(std::string_view line) noexcept = 0;  // Usage and refusals.

  protected:
    XtsMdEnvironment() = default;
    XtsMdEnvironment(const XtsMdEnvironment&) = default;
    XtsMdEnvironment& operator=(const XtsMdEnvironment&) = default;
};

std::string_view xts_md_usage() noexcept;

// Parse, guard, configuration, credentials, transports, run, report. Returns
// one of the xts_md_exit_* codes.
int run_xts_md_cli(std::span<const std::string_view> args, XtsMdEnvironment& environment) noexcept;

}  // namespace live_transport
