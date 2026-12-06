#pragma once

// 1-lot options canary drill (LIVE-TR-004; TPLAT-065 authorization record
// section 2; ADR-0005 H4-H10).
//
// The logic behind the live_canary_drill binary, kept in the harness library
// so that the offline tests can drive every part of it without a socket. The
// binary (tools/live_canary_drill.cpp) only wires the production REST
// transport, the process environment, and the standard streams into
// run_canary_cli().
//
// Human Owner rulings (LIVE-TR-004 Gate 0, 2026-10-03): the drill is a
// standalone harness binary like live_handshake_drill. It links no core
// library and changes no core type; the core's compile-time NO-GO is
// untouched. Its safety controls are its own: the guard, the envelope check,
// and an in-process fail-closed latch (CanaryLatch). The margin check (Q18)
// is not applied: the order is a BUY of one option lot bounded by the premium
// cap. These controls are not the core controls named in TPLAT-065 section 5.
//
// Running the binary against a real endpoint is not authorized by LIVE-TR-004.
// It needs every precondition of TPLAT-044 section 9.4 and the TPLAT-065 run
// gate (section 7), which fixes the contract, the date and window, and the
// restart treatment.
//
// Guard and envelope: nothing is read from the environment and no transport
// is created unless the command line carries --execute-canary, a valid
// --auth-id, and order parameters inside the binding envelope:
//   - the limit price is on the tick, and at least min_distance_ticks ticks and
//     at least min_distance_paise below the operator-entered best bid;
//   - limit price x lot size is at most premium_cap_paise;
//   - the side is BUY and the quantity is exactly one lot. Neither is an
//     input: the drill always sends the configured BUY value and the lot size.
// Prices are handled as integer paise; no floating point is used.
//
// Sequence (one order per process; no retry of a placement):
//   1. SESSION: log in; the token is held as a Credential.
//   2. PLACE: one passive limit BUY, tagged with a fresh order tag.
//   3. CONFIRM_OPEN: poll the order book until the tagged order is OPEN with
//      nothing filled.
//   4. CANCEL: one cancel request for the order.
//   5. CONFIRM_CANCELLED: poll until the order is CANCELLED with nothing
//      filled.
// Any anomaly trips the latch. A cancel is still sent for an order that may
// be working, and the run ends in one of three outcomes:
//   PASS                    every step passed;
//   FAIL                    a step failed, and the order book shows no working
//                           order and nothing filled;
//   MANUAL_ACTION_REQUIRED  the order may be working or filled: the Lead
//                           Operator cancels or checks it from the dealer
//                           terminal at once (TPLAT-065 section 3 item 5).
//
// Every host, path, field name, header name, status value, and protocol value
// is injected at run time; none is written in this repository (ADR-0005 H8).
// Request bodies and headers that carry a credential or token are wiped after
// the send; response bodies are wiped once read (H9).
//
// Output (H10): one envelope line, one line per step, and one summary line,
// holding only step names, results, HTTP status codes, latencies, poll
// counts, the drill's own order-state classification, the filled quantity,
// the premium and distance of the envelope check, and error names with their
// numeric codes. No credential, token, auth id, order id, order tag,
// instrument id, URI, path, or payload is printed.
//
// Nothing here throws.

#include <live_transport/credential.hpp>
#include <live_transport/handshake_drill.hpp>
#include <live_transport/transport_config.hpp>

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
// Binding envelope (TPLAT-065 section 2 items 5-7)
// ---------------------------------------------------------------------------

inline constexpr std::uint64_t canary_premium_cap_paise = 500000;  // Rs 5,000
inline constexpr std::uint64_t canary_min_distance_ticks = 15;
inline constexpr std::uint64_t canary_min_distance_paise = 75;  // Rs 0.75
inline constexpr std::uint64_t canary_max_lot_size = 100000;
inline constexpr std::uint64_t canary_max_price_paise = 9999999;  // Rs 99,999.99
inline constexpr std::uint64_t canary_max_instrument_id = 2147483647;

// Parses a price in rupees: 1 to 5 integer digits, optionally '.' and 1 or 2
// decimal digits; greater than zero. Returns paise.
std::optional<std::uint64_t> parse_price_paise(std::string_view text) noexcept;

// "<rupees>.<two digits>".
std::string format_paise(std::uint64_t paise);

struct CanaryOrderParameters {
    std::uint64_t instrument_id{0};
    std::uint64_t lot_size{0};
    std::uint64_t tick_paise{0};
    std::uint64_t best_bid_paise{0};
    std::uint64_t limit_paise{0};
};

// Numeric values may be reported; never change or reuse them.
enum class CanaryEnvelopeRefusal : std::uint8_t {
    LOT_SIZE_INVALID = 0,
    TICK_INVALID = 1,
    PRICE_INVALID = 2,
    LIMIT_NOT_ON_TICK = 3,
    DISTANCE_BELOW_MIN_TICKS = 4,
    DISTANCE_BELOW_MIN_PAISE = 5,
    PREMIUM_ABOVE_CAP = 6,
    INSTRUMENT_INVALID = 7,
};

std::string_view to_string(CanaryEnvelopeRefusal v) noexcept;

struct CanaryEnvelope {
    std::uint64_t premium_paise;   // limit x lot size
    std::uint64_t distance_ticks;  // whole ticks between the limit and the best bid
    std::uint64_t distance_paise;
};

// The checks of the binding envelope, in a fixed order. Pure.
std::variant<CanaryEnvelope, CanaryEnvelopeRefusal>
check_canary_envelope(const CanaryOrderParameters& p) noexcept;

// ---------------------------------------------------------------------------
// Command line
// ---------------------------------------------------------------------------

inline constexpr std::string_view flag_execute_canary = "--execute-canary";
inline constexpr std::string_view flag_place_path = "--place-path";
inline constexpr std::string_view flag_cancel_path = "--cancel-path";
inline constexpr std::string_view flag_instrument_id = "--instrument-id";
inline constexpr std::string_view flag_lot_size = "--lot-size";
inline constexpr std::string_view flag_tick_size = "--tick-size";
inline constexpr std::string_view flag_best_bid = "--best-bid";
inline constexpr std::string_view flag_limit_price = "--limit-price";
// --auth-id, --rest-base-uri, --session-path, and --orders-path are shared
// with the handshake drill (handshake_drill.hpp).

struct CanaryOptions {
    bool execute{false};
    std::optional<std::string> auth_id;
    std::optional<std::string> rest_base_uri;
    std::optional<std::string> session_path;
    std::optional<std::string> orders_path;
    std::optional<std::string> place_path;
    std::optional<std::string> cancel_path;
    std::optional<std::uint64_t> instrument_id;
    std::optional<std::uint64_t> lot_size;
    std::optional<std::uint64_t> tick_paise;
    std::optional<std::uint64_t> best_bid_paise;
    std::optional<std::uint64_t> limit_paise;
    // The --LT_KEY=value arguments, plus the base URI under key_rest_base_uri.
    // Takes precedence over the environment.
    MapConfigSource config;

    // nullopt unless every order parameter was given.
    [[nodiscard]] std::optional<CanaryOrderParameters> order() const noexcept;
};

// Parses the arguments after the program name, with the refusals of
// parse_drill_arguments(). Every flag except the guard's is required
// (INCOMPLETE names the first missing one). Checks each value's form, not the
// guard or the envelope.
std::variant<CanaryOptions, DrillArgFailure>
parse_canary_arguments(std::span<const std::string_view> args) noexcept;

// nullopt only if both --execute-canary and a valid --auth-id were given.
std::optional<DrillGuardRefusal> check_canary_guard(const CanaryOptions& options) noexcept;

// ---------------------------------------------------------------------------
// Order vocabulary (injected; unconfirmed by the broker)
// ---------------------------------------------------------------------------

inline constexpr std::string_view key_canary_place_instrument_field =
    "LT_CANARY_PLACE_INSTRUMENT_FIELD";
inline constexpr std::string_view key_canary_place_quantity_field =
    "LT_CANARY_PLACE_QUANTITY_FIELD";
inline constexpr std::string_view key_canary_place_limit_price_field =
    "LT_CANARY_PLACE_LIMIT_PRICE_FIELD";
inline constexpr std::string_view key_canary_place_side_field = "LT_CANARY_PLACE_SIDE_FIELD";
inline constexpr std::string_view key_canary_place_side_buy_value =
    "LT_CANARY_PLACE_SIDE_BUY_VALUE";
inline constexpr std::string_view key_canary_place_tag_field = "LT_CANARY_PLACE_TAG_FIELD";
inline constexpr std::string_view key_canary_place_static_strings =
    "LT_CANARY_PLACE_STATIC_STRINGS";
inline constexpr std::string_view key_canary_place_static_numbers =
    "LT_CANARY_PLACE_STATIC_NUMBERS";
inline constexpr std::string_view key_canary_place_order_id_path = "LT_CANARY_PLACE_ORDER_ID_PATH";
inline constexpr std::string_view key_canary_cancel_method = "LT_CANARY_CANCEL_METHOD";
inline constexpr std::string_view key_canary_cancel_order_id_param =
    "LT_CANARY_CANCEL_ORDER_ID_PARAM";
inline constexpr std::string_view key_canary_cancel_tag_param = "LT_CANARY_CANCEL_TAG_PARAM";
inline constexpr std::string_view key_canary_cancel_static_params =
    "LT_CANARY_CANCEL_STATIC_PARAMS";
inline constexpr std::string_view key_canary_book_tag_field = "LT_CANARY_BOOK_TAG_FIELD";
inline constexpr std::string_view key_canary_book_order_id_field = "LT_CANARY_BOOK_ORDER_ID_FIELD";
inline constexpr std::string_view key_canary_book_status_field = "LT_CANARY_BOOK_STATUS_FIELD";
inline constexpr std::string_view key_canary_book_filled_field = "LT_CANARY_BOOK_FILLED_FIELD";
inline constexpr std::string_view key_canary_status_open = "LT_CANARY_STATUS_OPEN";
inline constexpr std::string_view key_canary_status_cancelled = "LT_CANARY_STATUS_CANCELLED";
inline constexpr std::string_view key_canary_status_rejected = "LT_CANARY_STATUS_REJECTED";
inline constexpr std::string_view key_canary_status_filled = "LT_CANARY_STATUS_FILLED";
inline constexpr std::string_view key_canary_tag_prefix = "LT_CANARY_TAG_PREFIX";
inline constexpr std::string_view key_canary_poll_interval_ms = "LT_CANARY_POLL_INTERVAL_MS";
inline constexpr std::string_view key_canary_state_timeout_ms = "LT_CANARY_STATE_TIMEOUT_MS";

inline constexpr std::size_t max_canary_static_fields = 12;
inline constexpr std::size_t max_canary_status_values = 8;
inline constexpr std::size_t max_canary_tag_prefix = 6;
inline constexpr std::size_t max_canary_tag_size = 20;
inline constexpr std::uint32_t min_canary_poll_interval_ms = 1000;
inline constexpr std::uint32_t max_canary_poll_interval_ms = 5000;
inline constexpr std::uint32_t min_canary_state_timeout_ms = 2000;
inline constexpr std::uint32_t max_canary_state_timeout_ms = 60000;

struct CanaryVocabulary {
    // Placement body member names; the side member always carries
    // side_buy_value.
    std::string instrument_field;
    std::string quantity_field;
    std::string limit_price_field;
    std::string side_field;
    std::string side_buy_value;
    std::string tag_field;
    // Further members, "name:value,...": strings are protocol identifiers,
    // numbers are decimal digits. Optional.
    std::vector<std::pair<std::string, std::string>> static_strings;
    std::vector<std::pair<std::string, std::string>> static_numbers;
    // Member names from the root of the placement response to the order id.
    std::vector<std::string> order_id_path;
    // Cancel: DELETE carries the parameters in the query; POST and PUT in a
    // JSON body. The tag parameter is optional.
    trading_platform::adapters::HttpMethod cancel_method{
        trading_platform::adapters::HttpMethod::DELETE_};
    std::string cancel_order_id_param;
    std::optional<std::string> cancel_tag_param;
    std::vector<std::pair<std::string, std::string>> cancel_static_params;
    // Order book entry member names.
    std::string book_tag_field;
    std::string book_order_id_field;
    std::string book_status_field;
    std::string book_filled_field;
    // Status values (protocol identifiers), pairwise disjoint.
    std::vector<std::string> status_open;
    std::vector<std::string> status_cancelled;
    std::vector<std::string> status_rejected;
    std::vector<std::string> status_filled;
    std::string tag_prefix;
    std::chrono::milliseconds poll_interval{0};
    std::chrono::milliseconds state_timeout{0};
};

std::variant<CanaryVocabulary, ConfigError>
load_canary_vocabulary(const ConfigSource& source) noexcept;

// The order tag: prefix followed by the decimal seed modulo 10^14.
std::optional<std::string> make_canary_tag(std::string_view prefix, std::uint64_t seed);

// ---------------------------------------------------------------------------
// Fail-closed latch
// ---------------------------------------------------------------------------

// Numeric values may be reported; never change or reuse them.
enum class CanaryTripCause : std::uint8_t {
    PLACEMENT_UNCERTAIN = 0,
    OPEN_NOT_CONFIRMED = 1,
    FILL_DETECTED = 2,
    CANCEL_FAILED = 3,
    CANCEL_NOT_CONFIRMED = 4,
    ORDER_AMBIGUOUS = 5,
    UNEXPECTED_STATE = 6,
};

std::string_view to_string(CanaryTripCause v) noexcept;

// In-process and one-way. A placement is allowed once, while the latch is
// armed; the first trip cause is kept. Nothing resets it: a new placement
// needs a new process and a new order tag.
class CanaryLatch {
  public:
    // True exactly once, and only before any trip.
    [[nodiscard]] bool claim_placement() noexcept;
    void trip(CanaryTripCause cause) noexcept;

    [[nodiscard]] bool tripped() const noexcept { return cause_.has_value(); }
    [[nodiscard]] std::optional<CanaryTripCause> cause() const noexcept { return cause_; }
    [[nodiscard]] bool placement_claimed() const noexcept { return claimed_; }

  private:
    bool claimed_{false};
    std::optional<CanaryTripCause> cause_;
};

// ---------------------------------------------------------------------------
// Order book reading
// ---------------------------------------------------------------------------

// The drill's own classification; never a broker value.
enum class CanaryOrderState : std::uint8_t {
    ABSENT = 0,   // No book entry carries the tag.
    PENDING = 1,  // A status in none of the configured lists.
    OPEN = 2,
    CANCELLED = 3,
    REJECTED = 4,
    FILLED = 5,
    AMBIGUOUS = 6,  // More than one entry carries the tag.
};

std::string_view to_string(CanaryOrderState v) noexcept;

// An order id as the venue gave it: the text and whether it was a JSON number.
struct CanaryOrderId {
    std::string text;
    bool numeric{false};

    friend bool operator==(const CanaryOrderId&, const CanaryOrderId&) = default;
};

struct CanaryBookEntry {
    CanaryOrderState state{CanaryOrderState::ABSENT};
    std::uint64_t filled{0};
    std::optional<CanaryOrderId> order_id;
};

// Finds the entry carrying `tag` in the array at vocabulary's orders path.
std::variant<CanaryBookEntry, JsonPathError>
read_canary_book(std::string_view body, std::span<const std::string> array_path,
                 const CanaryVocabulary& vocabulary, std::string_view tag) noexcept;

// The order id at the vocabulary's path of a placement response: a string of
// 1..64 [A-Za-z0-9_-] or a non-negative integer.
std::variant<CanaryOrderId, JsonPathError>
read_canary_order_id(std::string_view body, const CanaryVocabulary& vocabulary) noexcept;

// Generic strict reads over the same JSON parser (LIVE-TR-009). A scalar's
// text is a number's literal or a string's decoded value; booleans, null,
// arrays, and objects have none.

// For each object element of the array at `array_path` (other elements are
// skipped), the scalar text of each of `fields`, in order (nullopt when the
// member is missing or not a scalar).
std::variant<std::vector<std::vector<std::optional<std::string>>>, JsonPathError>
read_json_object_rows(std::string_view body, std::span<const std::string> array_path,
                      std::span<const std::string> fields) noexcept;

// The scalar text at `path`.
std::variant<std::string, JsonPathError> read_json_scalar(std::string_view body,
                                                          std::span<const std::string> path) noexcept;

// ---------------------------------------------------------------------------
// Report (H10 allow-list)
// ---------------------------------------------------------------------------

enum class CanaryStep : std::uint8_t {
    SESSION = 0,
    PLACE = 1,
    CONFIRM_OPEN = 2,
    CANCEL = 3,
    CONFIRM_CANCELLED = 4,
};

// Numeric values may be reported; never change or reuse them.
enum class CanaryError : std::uint8_t {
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
    LATCH_TRIPPED = 11,
    STATE_TIMEOUT = 12,
    ORDER_REJECTED = 13,
    ORDER_FILLED = 14,
    ORDER_AMBIGUOUS = 15,
    UNEXPECTED_STATE = 16,
    ORDER_ID_UNKNOWN = 17,
    OUT_OF_MEMORY = 18,
};

enum class CanaryOutcome : std::uint8_t {
    PASS = 0,
    FAIL = 1,
    MANUAL_ACTION_REQUIRED = 2,
};

std::string_view to_string(CanaryStep v) noexcept;
std::string_view to_string(CanaryError v) noexcept;
std::string_view to_string(CanaryOutcome v) noexcept;

struct CanaryStepReport {
    CanaryStep step;
    DrillStepResult result;
    std::optional<CanaryError> error;
    std::optional<std::uint16_t> http_status;
    std::optional<std::chrono::milliseconds> latency;  // Round trip, or polling window.
    std::optional<std::uint32_t> polls;
    std::optional<CanaryOrderState> observed;
    std::optional<std::uint64_t> filled;

    // "canary step=<name> result=<result> [field=value ...]" in a fixed order.
    [[nodiscard]] std::string render() const;
};

struct CanaryReport {
    std::vector<CanaryStepReport> steps;
    CanaryOutcome outcome{CanaryOutcome::FAIL};
    std::optional<CanaryTripCause> trip;

    // "canary summary=<outcome> steps=<n> failed=<n> skipped=<n> latch=<ARMED|TRIPPED>
    // [trip=<cause>]".
    [[nodiscard]] std::string render_summary() const;
};

// ---------------------------------------------------------------------------
// Drill
// ---------------------------------------------------------------------------

struct CanaryPlan {
    std::string session_target;  // Base URI + session path.
    std::string orders_target;   // Base URI + orders path.
    std::string place_target;    // Base URI + place path.
    std::string cancel_target;   // Base URI + cancel path (no query).
    DrillRestVocabulary session_vocabulary;
    CanaryVocabulary vocabulary;
    CanaryOrderParameters order;
    std::string tag;
};

// Transport operation keys (telemetry; not wire values).
inline constexpr std::string_view canary_operation_session = "canary_session";
inline constexpr std::string_view canary_operation_place = "canary_place";
inline constexpr std::string_view canary_operation_book = "canary_book";
inline constexpr std::string_view canary_operation_cancel = "canary_cancel";

class CanaryDrill {
  public:
    // Runs the sequence. The envelope is checked again here; a plan outside it
    // places nothing. `latch` must be fresh (armed, unclaimed).
    static CanaryReport run(const CanaryPlan& plan,
                            trading_platform::adapters::HttpTransportPort& rest,
                            const DrillRestCredentials& credentials, DrillClock& clock,
                            CanaryLatch& latch) noexcept;

    // The placement body. nullopt on allocation failure.
    static std::optional<std::string> compose_place_body(const CanaryPlan& plan) noexcept;

    // The cancel request target and body (the body is empty for DELETE).
    static std::optional<std::pair<std::string, std::string>>
    compose_cancel(const CanaryPlan& plan, const CanaryOrderId& order_id) noexcept;

  private:
    // Appends the token header; the value goes straight into the header's
    // reserved buffer. The caller wipes the header after the send.
    static void add_token_header(trading_platform::adapters::HttpRequest& request,
                                 const DrillRestVocabulary& vocabulary, const Credential& token);
};

// ---------------------------------------------------------------------------
// Command-line driver
// ---------------------------------------------------------------------------

inline constexpr int canary_exit_pass = 0;
inline constexpr int canary_exit_failed = 1;         // No working order, nothing filled.
inline constexpr int canary_exit_refused = 2;        // Usage, guard, argument, or envelope.
inline constexpr int canary_exit_setup_failed = 3;   // Configuration, credential, or start-up.
inline constexpr int canary_exit_manual_action = 4;  // The order may be working or filled.

inline constexpr DrillCredentialNames canary_credential_names{
    "CANARY_REST_APP_KEY", "CANARY_REST_SECRET_KEY", {}, {}};

class CanaryEnvironment {
  public:
    virtual ~CanaryEnvironment() = default;
    // LT_ keys from the process environment (below the command line).
    [[nodiscard]] virtual const ConfigSource& configuration() noexcept = 0;
    virtual std::variant<DrillRestCredentials, DrillCredentialFailure>
    take_rest_credentials() noexcept = 0;
    virtual std::variant<std::unique_ptr<trading_platform::adapters::HttpTransportPort>,
                         StartupError>
    make_rest_transport(const RestConfig& config) noexcept = 0;
    virtual DrillClock& clock() noexcept = 0;
    // A value that differs between runs (the binary: milliseconds since the
    // epoch), for the order tag.
    [[nodiscard]] virtual std::uint64_t order_tag_seed() noexcept = 0;
    virtual void out(std::string_view line) noexcept = 0;  // Report lines.
    virtual void err(std::string_view line) noexcept = 0;  // Usage, refusals, manual-action notice.

  protected:
    CanaryEnvironment() = default;
    CanaryEnvironment(const CanaryEnvironment&) = default;
    CanaryEnvironment& operator=(const CanaryEnvironment&) = default;
};

std::string_view canary_usage() noexcept;

// Parse, guard, envelope, configuration, credentials, transport, run, report.
// Returns one of the canary_exit_* codes.
int run_canary_cli(std::span<const std::string_view> args, CanaryEnvironment& environment) noexcept;

}  // namespace live_transport
