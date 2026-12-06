#pragma once

// 1-lot short option strategy drill (LIVE-TR-005; core TPLAT-082 sections 2
// and 3; ADR-0005 H4-H10).
//
// The logic behind the live_strategy_drill binary, kept in the harness
// library so that the offline tests can drive every part of it without a
// socket. The binary (tools/live_strategy_drill.cpp) only wires the
// production REST and feed transports, the process environment, the master
// files, the local date, and the standard streams into run_strategy_cli().
//
// Authority: TPLAT-082 amends TPLAT-065 section 2 and TPLAT-044 section 9 for
// this drill only. Outside it, automated trading stays NO-GO. Running the
// binary against a real endpoint is not authorized by LIVE-TR-005: it needs
// every precondition of TPLAT-044 section 9.4 and the TPLAT-065 run gate.
// Like the canary drill, it links no core library; its controls are its own:
// the guard, the envelope, and an in-process fail-closed latch
// (StrategyLatch).
//
// Ratified choices (LIVE-TR-005 Phase 2, Human Owner, 2026-10-04):
//   1. Configuration: every vocabulary item and limit is injected through
//      LT_STRATEGY_* keys (plus the LT_DRILL_* session, LT_DHAN_* feed, and
//      LT_MAP_* master keys); no venue name is written here (H8).
//   2. Envelope: lot size exactly strategy_lot_size; stop loss 0.01 to 10.00
//      points; time limit 1 to 300 s; slippage buffer 1 to 20 ticks.
//   3. Instrument source, mutually exclusive: both masters and --spot-price
//      (the mapper picks the nearest weekly expiry and the ~1% OTM strike), or
//      both manual ids. Neither or a mix is refused.
//   4. The time limit runs from the moment the entry order is submitted.
//   5. Partial entry: the unfilled remainder is cancelled, the filled part is
//      squared off with a marketable limit, and the run ends in
//      MANUAL_ACTION_REQUIRED (exit 4).
//   6. Exit timeout: an exit order still unfilled after strategy_fill_window is
//      left working, and the run ends in MANUAL_ACTION_REQUIRED (the operator
//      squares off from the dealer terminal).
//   7. Feed packets are read with the wire hypotheses of the core header
//      dhan_market_data_adapter.hpp (dhan_feed_wire; every one UNCONFIRMED).
//
// Sequence (one entry and at most one exit order per process; no retry):
//   1. FEED: open the feed for the option (FULL mode) and wait for a fresh,
//      uncrossed best bid and ask.
//   2. SESSION: log in; the token is held as a Credential.
//   3. ENTRY_PLACE: one SELL limit of exactly one lot at the best bid. The
//      time limit starts here.
//   4. ENTRY_CONFIRM: read the order book for up to strategy_fill_window until
//      the order is filled.
//   5. ENTRY_CANCEL and ENTRY_CANCEL_CONFIRM, only when the entry is not fully
//      filled in the window: cancel and confirm. Nothing filled ends in FAIL; a
//      fill of any size is squared off (steps 7-8) and ends in
//      MANUAL_ACTION_REQUIRED.
//   6. HOLD: watch the feed until the time limit, the stop (best ask at or
//      above the entry limit plus the stop loss), a lost feed, or a stale
//      feed. A lost or stale feed trips the latch.
//   7. EXIT_PLACE: one BUY limit of the filled quantity at the best ask plus
//      the slippage buffer.
//   8. EXIT_CONFIRM: read the book for up to strategy_fill_window until it is
//      filled.
// The stop is measured from the entry limit price: a SELL limit fills at or
// above its limit, so the stop is never further from the fill than the
// configured points. Gaps can still lose more (TPLAT-082 section 2 item 9).
//
// Outcomes:
//   PASS                    entered, exited, flat, latch armed;
//   FAIL                    nothing filled and nothing working;
//   MANUAL_ACTION_REQUIRED  a position or a working order may remain: the Lead
//                           Operator squares off or checks it from the dealer
//                           terminal at once (TPLAT-082 section 2 item 10).
//
// Output (H10): one envelope line, one line per step, and one summary line,
// holding only step names, results, HTTP status codes, latencies, poll counts,
// the drill's own order-state classification, quantities, limit prices in
// paise, the hold's exit reason, and error names with their numeric codes. No
// credential, token, auth id, order id, order tag, instrument id, file path,
// URI, or payload is printed.
//
// Nothing here throws.

#include <live_transport/canary_drill.hpp>
#include <live_transport/credential.hpp>
#include <live_transport/handshake_drill.hpp>
#include <live_transport/instrument_mapper.hpp>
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
#include <variant>
#include <vector>

namespace live_transport {

// ---------------------------------------------------------------------------
// Binding envelope (TPLAT-082 section 2; ratified choice 2)
// ---------------------------------------------------------------------------

inline constexpr std::uint64_t strategy_lot_size = 65;
inline constexpr std::uint64_t strategy_min_stop_paise = 1;     // 0.01 points
inline constexpr std::uint64_t strategy_max_stop_paise = 1000;  // 10.00 points
inline constexpr std::uint32_t strategy_min_time_limit_s = 1;
inline constexpr std::uint32_t strategy_max_time_limit_s = 300;
inline constexpr std::uint32_t strategy_min_slippage_ticks = 1;
inline constexpr std::uint32_t strategy_max_slippage_ticks = 20;
inline constexpr std::chrono::milliseconds strategy_fill_window{5000};  // Entry and exit.
inline constexpr std::uint32_t strategy_otm_basis_points = 100;         // ~1% OTM
inline constexpr std::uint64_t strategy_strike_step_paise = 5000;       // 50-point strikes
inline constexpr std::uint64_t strategy_max_price_paise = 9999999;      // Rs 99,999.99

struct StrategyEnvelope {
    std::uint64_t stop_paise{0};
    std::chrono::seconds time_limit{0};
    std::uint32_t slippage_ticks{0};
};

// Numeric values may be reported; never change or reuse them.
enum class StrategyEnvelopeRefusal : std::uint8_t {
    STOP_OUT_OF_RANGE = 0,
    TIME_LIMIT_OUT_OF_RANGE = 1,
    SLIPPAGE_OUT_OF_RANGE = 2,
    LOT_SIZE_MISMATCH = 3,  // The contract's lot size is not strategy_lot_size.
    TICK_INVALID = 4,
    TICK_MISMATCH = 5,  // The master's tick size differs from --tick-size.
    INSTRUMENT_INVALID = 6,
    INSTRUMENT_NOT_FOUND = 7,  // The masters do not resolve one contract.
};

std::string_view to_string(StrategyEnvelopeRefusal v) noexcept;

std::optional<StrategyEnvelopeRefusal> check_strategy_envelope(const StrategyEnvelope& e) noexcept;

// ---------------------------------------------------------------------------
// Command line
// ---------------------------------------------------------------------------

inline constexpr std::string_view flag_execute_strategy = "--execute-strategy";
inline constexpr std::string_view flag_option_type = "--option-type";        // CALL or PUT
inline constexpr std::string_view flag_stop_loss = "--stop-loss";            // Points (rupees)
inline constexpr std::string_view flag_time_limit_s = "--time-limit-s";      // Seconds
inline constexpr std::string_view flag_slippage_ticks = "--slippage-ticks";  // Ticks
inline constexpr std::string_view flag_dhan_master = "--dhan-master";        // File path
inline constexpr std::string_view flag_xts_master = "--xts-master";          // File path
inline constexpr std::string_view flag_spot_price = "--spot-price";          // Rupees
inline constexpr std::string_view flag_spot_file = "--spot-file";            // File path (e.g. health.json)
inline constexpr std::string_view flag_xts_instrument_id = "--xts-instrument-id";
inline constexpr std::string_view flag_dhan_security_id = "--dhan-security-id";
// --auth-id, --rest-base-uri, --session-path, --orders-path, and --feed-uri
// are shared with the handshake drill; --place-path, --cancel-path, and
// --tick-size with the canary drill.

inline constexpr std::size_t max_master_path_size = 1024;

struct StrategyOptions {
    bool execute{false};
    std::optional<std::string> auth_id;
    std::optional<std::string> rest_base_uri;
    std::optional<std::string> session_path;
    std::optional<std::string> orders_path;
    std::optional<std::string> place_path;
    std::optional<std::string> cancel_path;
    std::optional<std::string> feed_uri;
    std::optional<OptionType> option_type;
    std::optional<std::uint64_t> stop_paise;
    std::optional<std::uint32_t> time_limit_s;
    std::optional<std::uint32_t> slippage_ticks;
    std::optional<std::uint64_t> tick_paise;
    // Instrument source A (masters).
    std::optional<std::string> dhan_master;
    std::optional<std::string> xts_master;
    std::optional<std::uint64_t> spot_paise;
    std::optional<std::string> spot_file;
    // Instrument source B (manual ids).
    std::optional<std::uint64_t> xts_instrument_id;
    std::optional<std::uint64_t> dhan_security_id;
    // The --LT_KEY=value arguments, plus the two URIs under key_rest_base_uri
    // and key_dhan_feed_uri. Takes precedence over the environment.
    MapConfigSource config;

    [[nodiscard]] bool masters_mode() const noexcept { return dhan_master.has_value(); }
    [[nodiscard]] StrategyEnvelope envelope() const noexcept;
};

// Parses the arguments after the program name, with the refusals of
// parse_drill_arguments(). Every common flag is required (INCOMPLETE names the
// first missing one). Exactly one instrument source: neither is NOTHING_TO_DO,
// a mix is INVALID_VALUE (naming the first manual flag), a partial group is
// INCOMPLETE. Checks each value's form, not the guard or the envelope.
std::variant<StrategyOptions, DrillArgFailure>
parse_strategy_arguments(std::span<const std::string_view> args) noexcept;

// Extracts "current_nifty_ltp" from health.json and returns the spot price in paise.
std::optional<std::uint64_t> parse_spot_from_health_json(std::string_view text) noexcept;

// nullopt only if both --execute-strategy and a valid --auth-id were given.
std::optional<DrillGuardRefusal> check_strategy_guard(const StrategyOptions& options) noexcept;

// ---------------------------------------------------------------------------
// Vocabulary (injected; unconfirmed by the broker)
// ---------------------------------------------------------------------------

// The order vocabulary has the canary drill's shape (CanaryVocabulary) under
// this prefix: LT_STRATEGY_PLACE_INSTRUMENT_FIELD, LT_STRATEGY_STATUS_OPEN,
// LT_STRATEGY_POLL_INTERVAL_MS, and so on. A refusal names the LT_STRATEGY_
// key. No LT_CANARY_ key is read.
inline constexpr std::string_view strategy_key_prefix = "LT_STRATEGY_";
inline constexpr std::string_view key_strategy_place_side_sell_value =
    "LT_STRATEGY_PLACE_SIDE_SELL_VALUE";
inline constexpr std::string_view key_strategy_feed_segment = "LT_STRATEGY_FEED_SEGMENT";
inline constexpr std::string_view key_strategy_feed_timeout_ms = "LT_STRATEGY_FEED_TIMEOUT_MS";

inline constexpr std::uint32_t min_strategy_feed_timeout_ms = 1000;
inline constexpr std::uint32_t max_strategy_feed_timeout_ms = 30000;

struct StrategyVocabulary {
    // side_buy_value is the exit side; side_sell_value the entry side.
    CanaryVocabulary order;
    std::string side_sell_value;
    // The feed's exchange segment code of the option (a key of LT_DHAN_SEGMENTS).
    std::uint8_t feed_segment{0};
    // No packet for the option within this window is a stale feed.
    std::chrono::milliseconds feed_timeout{0};
};

std::variant<StrategyVocabulary, ConfigError>
load_strategy_vocabulary(const ConfigSource& source) noexcept;

// ---------------------------------------------------------------------------
// Feed quotes (core dhan_feed_wire hypotheses, every one UNCONFIRMED)
// ---------------------------------------------------------------------------

struct StrategyQuote {
    std::uint64_t bid_paise{0};
    std::uint64_t ask_paise{0};

    friend bool operator==(const StrategyQuote&, const StrategyQuote&) = default;
};

// Numeric values may be reported; never change or reuse them.
enum class StrategyPacket : std::uint8_t {
    QUOTE = 0,       // A Full packet for the instrument with a usable bid and ask.
    DISCONNECT = 1,  // A venue Disconnect packet.
    OTHER = 2,       // Another instrument, another kind, or an unknown code.
    MALFORMED = 3,   // The instrument's Full packet with a bad length or price.
};

// Reads one packet. QUOTE needs both level-one prices positive, at most
// strategy_max_price_paise, and the book not crossed (bid <= ask). Prices are
// binary32 rupees, rounded to the nearest paisa.
StrategyPacket read_strategy_packet(std::span<const std::uint8_t> bytes,
                                    std::uint8_t exchange_segment, std::int32_t security_id,
                                    StrategyQuote& quote) noexcept;

// ---------------------------------------------------------------------------
// Fail-closed latch
// ---------------------------------------------------------------------------

// Numeric values may be reported; never change or reuse them.
enum class StrategyTripCause : std::uint8_t {
    PLACEMENT_UNCERTAIN = 0,
    ENTRY_NOT_CONFIRMED = 1,
    PARTIAL_FILL = 2,
    CANCEL_FAILED = 3,
    CANCEL_NOT_CONFIRMED = 4,
    ORDER_AMBIGUOUS = 5,
    UNEXPECTED_STATE = 6,
    FEED_LOST = 7,
    FEED_STALE = 8,
    EXIT_UNCERTAIN = 9,
    EXIT_NOT_FILLED = 10,
    EXIT_REJECTED = 11,
};

std::string_view to_string(StrategyTripCause v) noexcept;

// In-process and one-way. The entry is allowed once, while armed. The exit is
// allowed once, after the entry, even when tripped: it only reduces the
// position. The first trip cause is kept; nothing resets it.
class StrategyLatch {
  public:
    [[nodiscard]] bool claim_entry() noexcept;
    [[nodiscard]] bool claim_exit() noexcept;
    void trip(StrategyTripCause cause) noexcept;

    [[nodiscard]] bool tripped() const noexcept { return cause_.has_value(); }
    [[nodiscard]] std::optional<StrategyTripCause> cause() const noexcept { return cause_; }
    [[nodiscard]] bool entry_claimed() const noexcept { return entry_; }
    [[nodiscard]] bool exit_claimed() const noexcept { return exit_; }

  private:
    bool entry_{false};
    bool exit_{false};
    std::optional<StrategyTripCause> cause_;
};

// ---------------------------------------------------------------------------
// Report (H10 allow-list)
// ---------------------------------------------------------------------------

enum class StrategyStep : std::uint8_t {
    FEED = 0,
    SESSION = 1,
    ENTRY_PLACE = 2,
    ENTRY_CONFIRM = 3,
    ENTRY_CANCEL = 4,
    ENTRY_CANCEL_CONFIRM = 5,
    HOLD = 6,
    EXIT_PLACE = 7,
    EXIT_CONFIRM = 8,
};

inline constexpr std::size_t strategy_step_count = 9;

// Numeric values may be reported; never change or reuse them.
enum class StrategyError : std::uint8_t {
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
    ORDER_AMBIGUOUS = 14,
    UNEXPECTED_STATE = 15,
    ORDER_ID_UNKNOWN = 16,
    PARTIAL_FILL = 17,
    FEED_NOT_STARTED = 18,
    FEED_NOT_CONNECTED = 19,
    FEED_NO_QUOTE = 20,
    FEED_LOST = 21,
    FEED_STALE = 22,
    PRICE_INVALID = 23,  // A limit off the tick or out of range.
    OUT_OF_MEMORY = 24,
};

// Why the hold ended. Numeric values may be reported.
enum class StrategyExitReason : std::uint8_t {
    TIME_LIMIT = 0,
    STOP_LOSS = 1,
    FEED_LOST = 2,
    FEED_STALE = 3,
    ENTRY_INCOMPLETE = 4,  // A partial or late entry fill is squared off.
};

enum class StrategyOutcome : std::uint8_t {
    PASS = 0,
    FAIL = 1,
    MANUAL_ACTION_REQUIRED = 2,
};

std::string_view to_string(StrategyStep v) noexcept;
std::string_view to_string(StrategyError v) noexcept;
std::string_view to_string(StrategyExitReason v) noexcept;
std::string_view to_string(StrategyOutcome v) noexcept;

struct StrategyStepReport {
    StrategyStep step;
    DrillStepResult result;
    std::optional<StrategyError> error;
    std::optional<std::uint16_t> http_status;
    std::optional<std::chrono::milliseconds> latency;  // Round trip, or window.
    std::optional<std::uint32_t> polls;
    std::optional<CanaryOrderState> observed;
    std::optional<std::uint64_t> filled;
    std::optional<std::uint64_t> limit_paise;       // ENTRY_PLACE and EXIT_PLACE.
    std::optional<StrategyExitReason> exit_reason;  // HOLD.

    // "strategy step=<name> result=<result> [field=value ...]" in a fixed order.
    [[nodiscard]] std::string render() const;
};

struct StrategyReport {
    std::vector<StrategyStepReport> steps;  // One per StrategyStep, in order.
    StrategyOutcome outcome{StrategyOutcome::FAIL};
    std::optional<StrategyTripCause> trip;

    // "strategy summary=<outcome> steps=<n> failed=<n> skipped=<n>
    // latch=<ARMED|TRIPPED> [trip=<cause>]".
    [[nodiscard]] std::string render_summary() const;
};

// ---------------------------------------------------------------------------
// Drill
// ---------------------------------------------------------------------------

struct StrategyInstrument {
    std::uint64_t xts_instrument_id{0};
    std::int32_t dhan_security_id{0};
    std::uint64_t lot_size{0};
    std::uint64_t tick_paise{0};
};

struct StrategyPlan {
    std::string session_target;  // Base URI + session path.
    std::string orders_target;   // Base URI + orders path.
    std::string place_target;    // Base URI + place path.
    std::string cancel_target;   // Base URI + cancel path (no query).
    DrillRestVocabulary session_vocabulary;
    StrategyVocabulary vocabulary;
    StrategyInstrument instrument;
    StrategyEnvelope envelope;
    std::string entry_tag;
    std::string exit_tag;
};

// Transport operation keys (telemetry; not wire values).
inline constexpr std::string_view strategy_operation_session = "strategy_session";
inline constexpr std::string_view strategy_operation_place = "strategy_place";
inline constexpr std::string_view strategy_operation_book = "strategy_book";
inline constexpr std::string_view strategy_operation_cancel = "strategy_cancel";

class StrategyDrill {
  public:
    // Runs the sequence. The envelope is checked again here; a plan outside it
    // places nothing. `latch` must be fresh. The feed is opened and closed
    // here.
    static StrategyReport run(const StrategyPlan& plan,
                              trading_platform::adapters::HttpTransportPort& rest,
                              const DrillRestCredentials& credentials,
                              trading_platform::adapters::DhanFeedTransportPort& feed,
                              DrillClock& clock, StrategyLatch& latch) noexcept;

    // A placement body for `side_value`, `quantity`, `limit_paise`, and `tag`.
    // nullopt on allocation failure.
    static std::optional<std::string> compose_place_body(const StrategyPlan& plan,
                                                         std::string_view side_value,
                                                         std::uint64_t quantity,
                                                         std::uint64_t limit_paise,
                                                         std::string_view tag) noexcept;

    // The cancel request target and body (the body is empty for DELETE).
    static std::optional<std::pair<std::string, std::string>>
    compose_cancel(const StrategyPlan& plan, const CanaryOrderId& order_id,
                   std::string_view tag) noexcept;

  private:
    // Appends the token header; the caller wipes it after the send.
    static void add_token_header(trading_platform::adapters::HttpRequest& request,
                                 const DrillRestVocabulary& vocabulary, const Credential& token);

    friend class StrategyRun;
};

// ---------------------------------------------------------------------------
// Command-line driver
// ---------------------------------------------------------------------------

inline constexpr int strategy_exit_pass = 0;
inline constexpr int strategy_exit_failed = 1;         // Nothing filled, nothing working.
inline constexpr int strategy_exit_refused = 2;        // Usage, guard, argument, or envelope.
inline constexpr int strategy_exit_setup_failed = 3;   // Configuration, file, credential, start-up.
inline constexpr int strategy_exit_manual_action = 4;  // A position or order may remain.

inline constexpr DrillCredentialNames strategy_credential_names{
    "STRATEGY_REST_APP_KEY", "STRATEGY_REST_SECRET_KEY", "STRATEGY_FEED_TOKEN",
    "STRATEGY_FEED_CLIENT_ID"};

// Why a master file could not be read. Numeric values may be reported.
enum class MasterFileError : std::uint8_t {
    NOT_FOUND = 0,
    READ_FAILED = 1,
    TOO_LARGE = 2,
    OUT_OF_MEMORY = 3,
};

std::string_view to_string(MasterFileError v) noexcept;

class StrategyEnvironment {
  public:
    virtual ~StrategyEnvironment() = default;
    // LT_ keys from the process environment (below the command line).
    [[nodiscard]] virtual const ConfigSource& configuration() noexcept = 0;
    virtual std::variant<DrillRestCredentials, DrillCredentialFailure>
    take_rest_credentials() noexcept = 0;
    virtual std::variant<WinDhanFeedTransport::Credentials, DrillCredentialFailure>
    take_feed_credentials() noexcept = 0;
    virtual std::variant<std::unique_ptr<trading_platform::adapters::HttpTransportPort>,
                         StartupError>
    make_rest_transport(const RestConfig& config) noexcept = 0;
    virtual std::variant<std::unique_ptr<trading_platform::adapters::DhanFeedTransportPort>,
                         StartupError>
    make_feed_transport(const StreamConfig& config, DhanVocabulary vocabulary,
                        WinDhanFeedTransport::Credentials credentials) noexcept = 0;
    // The whole file, at most max_master_bytes.
    virtual std::variant<std::string, MasterFileError>
    read_master(std::string_view path) noexcept = 0;
    // Today's local date, YYYY-MM-DD.
    [[nodiscard]] virtual std::optional<std::string> run_date() noexcept = 0;
    virtual DrillClock& clock() noexcept = 0;
    // A value that differs between runs, for the order tags.
    [[nodiscard]] virtual std::uint64_t order_tag_seed() noexcept = 0;
    virtual void out(std::string_view line) noexcept = 0;  // Report lines.
    virtual void err(std::string_view line) noexcept = 0;  // Usage, refusals, manual-action notice.

  protected:
    StrategyEnvironment() = default;
    StrategyEnvironment(const StrategyEnvironment&) = default;
    StrategyEnvironment& operator=(const StrategyEnvironment&) = default;
};

std::string_view strategy_usage() noexcept;

// Parse, guard, envelope, configuration, masters, credentials, transports,
// run, report. Returns one of the strategy_exit_* codes.
int run_strategy_cli(std::span<const std::string_view> args,
                     StrategyEnvironment& environment) noexcept;

}  // namespace live_transport
