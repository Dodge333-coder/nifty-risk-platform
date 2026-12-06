#pragma once

// Off-hours handshake drill (LIVE-TR-002; ADR-0005 H3-H10).
//
// The logic behind the live_handshake_drill binary, kept in the harness
// library so that the offline tests can drive every part of it without a
// socket. The binary itself (tools/live_handshake_drill.cpp) only wires the
// production transports, the process environment, and the standard streams
// into run_drill_cli().
//
// Guard: nothing is read from the environment and no transport is created
// unless the command line carries both --execute-drill and a valid
// --auth-id. Without them the drill prints its usage and exits with
// drill_exit_refused. Running the binary against a real endpoint is not
// authorized by LIVE-TR-002; it needs the ADR-0005 H11 sequence, a ruling on
// ADR-0005 open question 1, and its own Gate 0.
//
// Steps, read-only (no order is placed, modified, or cancelled):
//   1. REST session: POST to the injected session path; the session token is
//      read from the injected JSON path into a Credential.
//   2. REST order query: GET the injected orders path with the token in the
//      injected header; only the length of the array at the injected JSON
//      path is kept.
//   3. Feed: open the DhanHQ feed with the injected subscription, count the
//      frames that arrive within the feed timeout, then close.
// Steps 1 and 2 run when --rest-base-uri is given, step 3 when --feed-uri is
// given; at least one of them is required.
//
// Every host, path, field name, header name, and protocol value is injected
// at run time; none is written in this repository (ADR-0005 H8). The request
// body carries the credentials, so it is composed in a SecretString and wiped
// after the send; response bodies are wiped once read (H9).
//
// Output (H10): one line per step and one summary line, holding only step
// names, results, HTTP status codes, latencies in milliseconds, the order
// count, the feed frame counts, and error names with their numeric codes.
// No credential, token, client id, auth id, order field, URI, path, or
// payload is ever printed; refusals name a flag or a key, never a value.
//
// Nothing here throws.

#include <live_transport/credential.hpp>
#include <live_transport/redaction.hpp>
#include <live_transport/transport_config.hpp>
#include <live_transport/win_dhan_feed_transport.hpp>

#include <trading_platform/adapters/dhan_feed_transport_port.hpp>
#include <trading_platform/adapters/http_transport_port.hpp>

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

inline constexpr std::string_view flag_execute_drill = "--execute-drill";
inline constexpr std::string_view flag_auth_id = "--auth-id";
inline constexpr std::string_view flag_rest_base_uri = "--rest-base-uri";
inline constexpr std::string_view flag_session_path = "--session-path";
inline constexpr std::string_view flag_orders_path = "--orders-path";
inline constexpr std::string_view flag_feed_uri = "--feed-uri";
inline constexpr std::string_view flag_feed_sub_payload = "--feed-sub-payload";
inline constexpr std::string_view flag_feed_timeout_ms = "--feed-timeout-ms";

inline constexpr std::size_t max_auth_id_size = 64;
inline constexpr std::size_t max_drill_path_size = 512;
inline constexpr std::size_t max_feed_instruments = 100;
inline constexpr std::chrono::milliseconds default_feed_timeout{5000};
inline constexpr std::chrono::milliseconds min_feed_timeout{100};
inline constexpr std::chrono::milliseconds max_feed_timeout{60000};

// Why a command line was refused. Numeric values may be reported.
enum class DrillArgError : std::uint8_t {
    UNKNOWN_ARGUMENT = 0,  // Not a drill flag and not --LT_KEY=value.
    MALFORMED = 1,         // A flag without its value, or a value on --execute-drill.
    DUPLICATE = 2,         // A flag or key given twice.
    INVALID_VALUE = 3,     // A value that fails its check (scheme, path, format, range).
    INCOMPLETE = 4,        // A step's group of flags is only partly given.
    NOTHING_TO_DO = 5,     // Neither --rest-base-uri nor --feed-uri.
    OUT_OF_MEMORY = 6,
};

std::string_view to_string(DrillArgError v) noexcept;

// `argument` is the 0-based index of the refused argument (args.size() when
// no single argument is at fault); `flag` is a fixed flag name or empty. The
// argument's text is never kept.
struct DrillArgFailure {
    DrillArgError kind;
    std::size_t argument;
    std::string_view flag;
};

struct DrillOptions {
    bool execute{false};
    std::optional<std::string> auth_id;
    std::optional<std::string> rest_base_uri;
    std::optional<std::string> session_path;
    std::optional<std::string> orders_path;
    std::optional<std::string> feed_uri;
    std::optional<trading_platform::adapters::DhanFeedSubscription> feed_subscription;
    std::chrono::milliseconds feed_timeout{default_feed_timeout};
    // The --LT_KEY=value arguments, plus the two URIs under key_rest_base_uri
    // and key_dhan_feed_uri. Takes precedence over the environment.
    MapConfigSource config;

    [[nodiscard]] bool rest_enabled() const noexcept { return rest_base_uri.has_value(); }
    [[nodiscard]] bool feed_enabled() const noexcept { return feed_uri.has_value(); }
};

// Parses the arguments after the program name. Flags take the form
// --flag=value (--execute-drill takes none); --LT_KEY=value passes a harness
// configuration key through (not LT_REST_BASE_URI or LT_DHAN_FEED_URI, which
// have their own flags). Checks each value's form, not the guard.
std::variant<DrillOptions, DrillArgFailure>
parse_drill_arguments(std::span<const std::string_view> args) noexcept;

// 1..max_auth_id_size of [A-Za-z0-9_-].
bool is_valid_auth_id(std::string_view id) noexcept;

// '/' followed by printable non-space ASCII without '?' or '#', at most
// max_drill_path_size characters.
bool is_valid_drill_path(std::string_view path) noexcept;

// MODE:segment:security_id[,segment:security_id...], MODE one of TICKER,
// QUOTE, FULL; segment 0..255; security id 0..2147483647; 1 to
// max_feed_instruments instruments.
std::optional<trading_platform::adapters::DhanFeedSubscription>
parse_feed_subscription(std::string_view text) noexcept;

enum class DrillGuardRefusal : std::uint8_t {
    EXECUTE_FLAG_MISSING = 0,
    AUTH_ID_MISSING = 1,
};

std::string_view to_string(DrillGuardRefusal v) noexcept;

// nullopt only if both --execute-drill and --auth-id were given.
std::optional<DrillGuardRefusal> check_drill_guard(const DrillOptions& options) noexcept;

// ---------------------------------------------------------------------------
// REST vocabulary (injected; unconfirmed by the broker)
// ---------------------------------------------------------------------------

inline constexpr std::string_view key_drill_session_app_key_field = "LT_DRILL_SESSION_APP_KEY_FIELD";
inline constexpr std::string_view key_drill_session_secret_field = "LT_DRILL_SESSION_SECRET_FIELD";
inline constexpr std::string_view key_drill_session_static_fields = "LT_DRILL_SESSION_STATIC_FIELDS";
inline constexpr std::string_view key_drill_token_path = "LT_DRILL_TOKEN_PATH";
inline constexpr std::string_view key_drill_auth_header = "LT_DRILL_AUTH_HEADER";
inline constexpr std::string_view key_drill_orders_array_path = "LT_DRILL_ORDERS_ARRAY_PATH";

inline constexpr std::size_t max_json_path_segments = 8;
inline constexpr std::size_t max_static_fields = 8;

struct DrillRestVocabulary {
    // Session body member names for the two credentials.
    std::string app_key_field;
    std::string secret_field;
    // Further session body members, "name:value,..." (both protocol
    // identifiers); optional.
    std::vector<std::pair<std::string, std::string>> static_fields;
    // Member names from the root to the session token (a JSON string).
    std::vector<std::string> token_path;
    // The request header that carries the token, as is.
    std::string auth_header;
    // Member names from the root to the order array; empty for the root
    // itself (configured as "$").
    std::vector<std::string> orders_array_path;
};

std::variant<DrillRestVocabulary, ConfigError>
load_drill_rest_vocabulary(const ConfigSource& source) noexcept;

// ---------------------------------------------------------------------------
// Credentials (Human-only; no offline test reads a real one)
// ---------------------------------------------------------------------------

struct DrillCredentialNames {
    std::string_view rest_app_key;
    std::string_view rest_secret_key;
    std::string_view feed_token;
    std::string_view feed_client_id;
};

inline constexpr DrillCredentialNames drill_credential_names{
    "DRILL_REST_APP_KEY", "DRILL_REST_SECRET_KEY", "DRILL_FEED_TOKEN", "DRILL_FEED_CLIENT_ID"};

struct DrillRestCredentials {
    Credential app_key;
    Credential secret_key;
};

enum class DrillCredentialError : std::uint8_t {
    MISSING = 0,
    INVALID = 1,
    ENVIRONMENT_ERROR = 2,
    NOT_SCRUBBED = 3,  // The variable is still in the environment after the read.
};

std::string_view to_string(DrillCredentialError v) noexcept;

// Names the variable, never its value.
struct DrillCredentialFailure {
    DrillCredentialError kind;
    std::string_view variable;
};

// Each reads both variables of its group (each is removed whether or not it
// is valid), then confirms neither is left in the environment.
std::variant<DrillRestCredentials, DrillCredentialFailure>
take_drill_rest_credentials(const DrillCredentialNames& names) noexcept;
std::variant<WinDhanFeedTransport::Credentials, DrillCredentialFailure>
take_drill_feed_credentials(const DrillCredentialNames& names) noexcept;

// ---------------------------------------------------------------------------
// Strict JSON path reads (RFC 8259)
// ---------------------------------------------------------------------------

inline constexpr std::size_t drill_json_max_depth = 16;

enum class JsonPathError : std::uint8_t {
    MALFORMED = 0,  // Not strict JSON: syntax, duplicate member, bad escape or UTF-8.
    TOO_DEEP = 1,
    TOO_LARGE = 2,
    NOT_FOUND = 3,
    WRONG_TYPE = 4,
    VALUE_INVALID = 5,  // The string is not a valid Credential.
    OUT_OF_MEMORY = 6,
};

std::string_view to_string(JsonPathError v) noexcept;

// The number of elements of the array at `path`.
std::variant<std::size_t, JsonPathError>
json_array_length(std::string_view body, std::span<const std::string> path) noexcept;

// The string at `path`, as a Credential. The decoded value is held only in
// wiped storage.
std::variant<Credential, JsonPathError>
json_take_credential(std::string_view body, std::span<const std::string> path) noexcept;

// ---------------------------------------------------------------------------
// Clock
// ---------------------------------------------------------------------------

class DrillClock {
  public:
    virtual ~DrillClock() = default;
    [[nodiscard]] virtual std::chrono::steady_clock::time_point now() noexcept = 0;
    virtual void sleep_for(std::chrono::milliseconds d) noexcept = 0;

  protected:
    DrillClock() = default;
    DrillClock(const DrillClock&) = default;
    DrillClock& operator=(const DrillClock&) = default;
};

// std::chrono::steady_clock and std::this_thread::sleep_for.
DrillClock& system_drill_clock() noexcept;

// ---------------------------------------------------------------------------
// Report (H10 allow-list)
// ---------------------------------------------------------------------------

enum class DrillStep : std::uint8_t {
    REST_SESSION = 0,
    REST_ORDERS = 1,
    FEED = 2,
};

enum class DrillStepResult : std::uint8_t {
    PASS = 0,
    FAIL = 1,
    SKIPPED = 2,
};

// Numeric values may be reported; never change or reuse them.
enum class DrillError : std::uint8_t {
    REQUEST_COMPOSITION_FAILED = 0,
    TRANSPORT_NOT_SENT = 1,
    TRANSPORT_OUTCOME_UNKNOWN = 2,
    HTTP_STATUS_UNEXPECTED = 3,
    BODY_MALFORMED = 4,
    BODY_TOO_DEEP = 5,
    BODY_TOO_LARGE = 6,
    FIELD_MISSING = 7,
    FIELD_TYPE_MISMATCH = 8,
    FIELD_VALUE_INVALID = 9,
    PREREQUISITE_FAILED = 10,
    FEED_NOT_STARTED = 11,
    FEED_NOT_CONNECTED = 12,
    OUT_OF_MEMORY = 13,
};

std::string_view to_string(DrillStep v) noexcept;
std::string_view to_string(DrillStepResult v) noexcept;
std::string_view to_string(DrillError v) noexcept;

struct DrillFeedCounts {
    std::uint64_t connected{0};
    std::uint64_t packets{0};
    std::uint64_t heartbeats{0};
    std::uint64_t disconnects{0};

    friend bool operator==(const DrillFeedCounts&, const DrillFeedCounts&) = default;
};

struct DrillStepReport {
    DrillStep step;
    DrillStepResult result;
    std::optional<DrillError> error;
    std::optional<std::uint16_t> http_status;
    std::optional<std::chrono::milliseconds> latency;  // REST round trip, or feed window.
    std::optional<std::uint64_t> order_count;
    std::optional<DrillFeedCounts> feed;

    // "drill step=<name> result=<result> [field=value ...]" in a fixed order.
    [[nodiscard]] std::string render() const;
};

struct DrillReport {
    std::vector<DrillStepReport> steps;

    // True if no step failed and at least one ran.
    [[nodiscard]] bool passed() const noexcept;
    // "drill summary=<PASS|FAIL> steps=<n> failed=<n> skipped=<n>".
    [[nodiscard]] std::string render_summary() const;
};

// ---------------------------------------------------------------------------
// Drill
// ---------------------------------------------------------------------------

struct DrillRestPlan {
    std::string session_target;  // Base URI + session path.
    std::string orders_target;   // Base URI + orders path.
    DrillRestVocabulary vocabulary;
};

struct DrillFeedPlan {
    trading_platform::adapters::DhanFeedSubscription subscription;
    std::chrono::milliseconds timeout;
};

struct DrillPlan {
    std::optional<DrillRestPlan> rest;
    std::optional<DrillFeedPlan> feed;
};

// Transport operation keys (telemetry; not wire values).
inline constexpr std::string_view drill_operation_session = "drill_session";
inline constexpr std::string_view drill_operation_orders = "drill_orders";

class HandshakeDrill {
  public:
    // Runs the planned steps in order. `rest` and `credentials` are used only
    // with plan.rest, `feed` only with plan.feed; a step whose port is
    // missing fails with PREREQUISITE_FAILED.
    static DrillReport run(const DrillPlan& plan,
                           trading_platform::adapters::HttpTransportPort* rest,
                           const DrillRestCredentials* credentials,
                           trading_platform::adapters::DhanFeedTransportPort* feed,
                           DrillClock& clock) noexcept;

    // The session body: {"<app>":"<key>","<secret>":"<key>",static...}, the
    // credentials JSON-escaped. nullopt on allocation failure.
    static std::optional<SecretString> compose_session_body(const DrillRestVocabulary& vocabulary,
                                                            const DrillRestCredentials& credentials) noexcept;

  private:
    static DrillStepReport run_session(const DrillRestPlan& plan,
                                       trading_platform::adapters::HttpTransportPort& rest,
                                       const DrillRestCredentials& credentials, DrillClock& clock,
                                       std::optional<Credential>& token) noexcept;
    static DrillStepReport run_orders(const DrillRestPlan& plan,
                                      trading_platform::adapters::HttpTransportPort& rest,
                                      const Credential& token, DrillClock& clock) noexcept;
    static DrillStepReport run_feed(const DrillFeedPlan& plan,
                                    trading_platform::adapters::DhanFeedTransportPort& feed,
                                    DrillClock& clock) noexcept;
};

// ---------------------------------------------------------------------------
// Command-line driver
// ---------------------------------------------------------------------------

inline constexpr int drill_exit_pass = 0;
inline constexpr int drill_exit_step_failed = 1;
inline constexpr int drill_exit_refused = 2;        // Usage, guard, or argument refusal.
inline constexpr int drill_exit_setup_failed = 3;   // Configuration, credential, or start-up.

// Everything the driver touches outside its own memory. The binary supplies
// the process environment and the WinHTTP transports; tests supply fakes.
class DrillEnvironment {
  public:
    virtual ~DrillEnvironment() = default;
    // LT_ keys from the process environment (below the command line).
    [[nodiscard]] virtual const ConfigSource& configuration() noexcept = 0;
    virtual std::variant<DrillRestCredentials, DrillCredentialFailure> take_rest_credentials() noexcept = 0;
    virtual std::variant<WinDhanFeedTransport::Credentials, DrillCredentialFailure>
    take_feed_credentials() noexcept = 0;
    virtual std::variant<std::unique_ptr<trading_platform::adapters::HttpTransportPort>, StartupError>
    make_rest_transport(const RestConfig& config) noexcept = 0;
    virtual std::variant<std::unique_ptr<trading_platform::adapters::DhanFeedTransportPort>, StartupError>
    make_feed_transport(const StreamConfig& config, DhanVocabulary vocabulary,
                        WinDhanFeedTransport::Credentials credentials) noexcept = 0;
    virtual DrillClock& clock() noexcept = 0;
    virtual void out(std::string_view line) noexcept = 0;  // Report lines.
    virtual void err(std::string_view line) noexcept = 0;  // Usage and refusals.

  protected:
    DrillEnvironment() = default;
    DrillEnvironment(const DrillEnvironment&) = default;
    DrillEnvironment& operator=(const DrillEnvironment&) = default;
};

std::string_view drill_usage() noexcept;

// Parse, guard, configuration, credentials, transports, run, report. Returns
// one of the drill_exit_* codes.
int run_drill_cli(std::span<const std::string_view> args, DrillEnvironment& environment) noexcept;

}  // namespace live_transport
