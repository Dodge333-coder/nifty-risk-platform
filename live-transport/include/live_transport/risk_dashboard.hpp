#pragma once

// Read-only live positions and risk surveillance dashboard (LIVE-TR-007;
// ADR-0005 H3-H10).
//
// The logic behind the live_risk_dashboard binary, kept in the harness
// library so that the offline tests can drive every part of it without a
// socket. The binary (tools/live_risk_dashboard.cpp) only wires the WinHTTP
// REST transport, the process environment, the master and spot files, the
// wall clock, the keyboard, and the console into run_risk_dashboard_cli().
//
// Live option prices (optional, --feed-uri): the DhanHQ market-data feed in
// Ticker mode for the open positions' contracts; the last traded price drives
// the LTP column and the unrealized P&L. The feed is subscription-only.
//
// Safety invariant: the dashboard is observational only. It has no way to
// place, modify, or cancel an order: the only requests it can compose are the
// session POST (RiskDashboard::login) and two GETs (positions and balance).
// No order vocabulary is read and no order path is accepted. The offline tests
// record every request a full run sends and check this.
//
// Running the binary against a real endpoint is not authorized by LIVE-TR-007:
// it needs the ADR-0005 H11 sequence (or a Human Owner ruling recorded like
// GOV-DEV-002) and its own run gate. LIMITED_LIVE and LIVE stay NO-GO.
//
// Sequence: parse and guard; configuration; masters; credentials; transport;
// one session login; then every refresh period: read the spot file, GET the
// positions, GET the balance, compute the analytics, and redraw. A failed
// fetch keeps the last good data on screen, marked STALE; the session is not
// retried (no second login in one process). The loop ends on 'q', Ctrl+C, or
// after --max-refreshes.
//
// Every host, path, query parameter, JSON member name, and header name is
// injected at run time (H8): the paths through flags, the rest through
// LT_RISK_* and LT_DRILL_* keys. No venue name or endpoint is written here.
//
// Output (H10): the console frame (and, with --html-out, the HTML page)
// shows what an operator needs to supervise the book: trading symbols,
// contract terms, quantities, prices, P&L, Greeks, margin, and the request
// results (HTTP status codes, latencies, error
// names). It never shows a credential, token, auth id, client id, instrument
// id, URI, path, or raw payload. Nothing is written to a file unless
// --html-out names one; that page holds the same fields as the console.
//
// Model: Black-Scholes without dividends; time to expiry in calendar hours to
// 15:30 IST on the expiry date, divided by 8760; one assumed volatility for
// every contract (--iv). 1-day delta-normal VaR. The stress grid revalues
// every resolved option in full (not a delta-gamma approximation) at each
// spot and volatility shock, at the same time to expiry. These are model
// numbers for surveillance, not a margin or settlement figure.
//
// Nothing here throws.

#include <live_transport/credential.hpp>
#include <live_transport/handshake_drill.hpp>
#include <live_transport/instrument_mapper.hpp>
#include <live_transport/strategy_drill.hpp>
#include <live_transport/transport_config.hpp>
#include <live_transport/win_dhan_feed_transport.hpp>

#include <trading_platform/adapters/dhan_feed_transport_port.hpp>
#include <trading_platform/adapters/http_transport_port.hpp>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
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
// Black-Scholes
// ---------------------------------------------------------------------------

inline constexpr double risk_default_rate = 0.065;  // 6.5%
inline constexpr double risk_default_iv = 0.135;    // 13.5%
inline constexpr double risk_hours_per_year = 8760.0;
inline constexpr double risk_days_per_year = 365.0;
inline constexpr double risk_trading_days = 252.0;
inline constexpr double risk_z95 = 1.645;
inline constexpr double risk_z99 = 2.326;

// Standard normal distribution and density.
double normal_cdf(double x) noexcept;
double normal_pdf(double x) noexcept;

struct OptionInputs {
    double spot{0.0};
    double strike{0.0};
    double years{0.0};  // Time to expiry; 0 at or after expiry.
    double rate{0.0};
    double vol{0.0};  // Annualized, as a fraction (0.135 = 13.5%).
    OptionType type{OptionType::CALL};
};

// Per unit of the underlying.
struct OptionGreeks {
    double price{0.0};
    double delta{0.0};
    double gamma{0.0};
    double theta_per_day{0.0};  // Per calendar day.
    double vega_per_pct{0.0};   // Per 1 percentage point of volatility.
};

// nullopt unless spot and strike are positive and finite, years and vol are
// finite and not negative, and rate is finite. At expiry (years == 0) or with
// zero volatility the price is the discounted forward intrinsic value, delta
// is 1, 0, or -1 by moneyness (0.5 or -0.5 exactly at the money), and gamma,
// vega, and theta are 0.
std::optional<OptionGreeks> black_scholes(const OptionInputs& in) noexcept;

// The volatility at which black_scholes gives `price` (in.vol
// is ignored), by bisection in [0.5%, 400%]. nullopt when years is 0, the price is
// not finite and positive, or it lies outside the prices of that range (e.g. below
// intrinsic value): the caller then falls back to the assumed IV.
std::optional<double> implied_vol(double price, const OptionInputs& in) noexcept;

// ---------------------------------------------------------------------------
// Calendar (IST, UTC+05:30, no daylight saving)
// ---------------------------------------------------------------------------

inline constexpr std::int64_t ist_offset_seconds = 19800;

// Seconds since the Unix epoch of 15:30:00 IST on `date` (YYYY-MM-DD).
std::optional<std::int64_t> expiry_close_utc_seconds(std::string_view date) noexcept;

// Calendar hours from `now_utc_seconds` to 15:30 IST on `expiry_date`, divided
// by 8760; 0 at or after that moment. nullopt for a bad date.
std::optional<double> years_to_expiry(std::int64_t now_utc_seconds,
                                      std::string_view expiry_date) noexcept;

// "YYYY-MM-DD HH:MM:SS IST".
std::string format_ist(std::int64_t utc_seconds);

// Weekday session times only; exchange holidays are not known here.
enum class MarketStatus : std::uint8_t {
    PRE_OPEN = 0,  // 09:00-09:15 IST
    OPEN = 1,      // 09:15-15:30 IST
    CLOSED = 2,
};

std::string_view to_string(MarketStatus v) noexcept;
MarketStatus market_status(std::int64_t utc_seconds) noexcept;

// The strike nearest the spot on a `step` grid (half up); nullopt for a
// non-positive or non-finite input.
std::optional<double> atm_strike(double spot, double step) noexcept;

// ---------------------------------------------------------------------------
// Positions and margin (injected vocabulary; unconfirmed by the broker)
// ---------------------------------------------------------------------------

inline constexpr std::string_view key_risk_positions_array_path = "LT_RISK_POSITIONS_ARRAY_PATH";
inline constexpr std::string_view key_risk_field_instrument_id = "LT_RISK_FIELD_INSTRUMENT_ID";
inline constexpr std::string_view key_risk_field_symbol = "LT_RISK_FIELD_SYMBOL";
inline constexpr std::string_view key_risk_field_segment = "LT_RISK_FIELD_SEGMENT";
inline constexpr std::string_view key_risk_field_buy_qty = "LT_RISK_FIELD_BUY_QTY";
inline constexpr std::string_view key_risk_field_sell_qty = "LT_RISK_FIELD_SELL_QTY";
inline constexpr std::string_view key_risk_field_net_qty = "LT_RISK_FIELD_NET_QTY";
inline constexpr std::string_view key_risk_field_buy_avg = "LT_RISK_FIELD_BUY_AVG";
inline constexpr std::string_view key_risk_field_sell_avg = "LT_RISK_FIELD_SELL_AVG";
inline constexpr std::string_view key_risk_field_net_avg = "LT_RISK_FIELD_NET_AVG";
inline constexpr std::string_view key_risk_field_realized = "LT_RISK_FIELD_REALIZED_PNL";
inline constexpr std::string_view key_risk_field_unrealized = "LT_RISK_FIELD_UNREALIZED_PNL";
// Paths into the balance response; numeric segments index arrays
// ("result.list.0.limits.cash"). The utilized key takes 1 to 4 paths,
// comma-separated, which are summed (for example SPAN and exposure).
inline constexpr std::string_view key_risk_balance_available_path = "LT_RISK_BALANCE_AVAILABLE_PATH";
inline constexpr std::string_view key_risk_balance_utilized_paths = "LT_RISK_BALANCE_UTILIZED_PATHS";
inline constexpr std::string_view key_risk_balance_collateral_path =
    "LT_RISK_BALANCE_COLLATERAL_PATH";  // Optional.
// Optional static query parameters, "name:value,...".
inline constexpr std::string_view key_risk_positions_static_params =
    "LT_RISK_POSITIONS_STATIC_PARAMS";
inline constexpr std::string_view key_risk_balance_static_params = "LT_RISK_BALANCE_STATIC_PARAMS";
// Static query parameters of the second (intraday) positions view written by
// --day-html-out, "name:value,..." (for example dayOrNet:DayWise).
inline constexpr std::string_view key_risk_day_positions_static_params =
    "LT_RISK_DAY_POSITIONS_STATIC_PARAMS";
// The query parameter that carries --dealer-client-id (required with it).
inline constexpr std::string_view key_risk_client_id_param = "LT_RISK_CLIENT_ID_PARAM";
// Optional extra balance figures shown beside the total, "Label:path,...",
// for example the SPAN and exposure parts of the margin. A path the body does
// not have shows as "-" (never an error).
inline constexpr std::string_view key_risk_balance_detail_paths = "LT_RISK_BALANCE_DETAIL_PATHS";
// With --feed-uri: the feed's exchange segment code of the option contracts
// (a key of LT_DHAN_SEGMENTS).
inline constexpr std::string_view key_risk_feed_segment = "LT_RISK_FEED_SEGMENT";

inline constexpr std::size_t max_risk_positions = 1000;
inline constexpr std::size_t max_risk_detail_paths = 6;
inline constexpr std::size_t max_risk_utilized_paths = 4;
inline constexpr std::size_t max_risk_static_params = 8;
inline constexpr std::size_t risk_json_max_depth = 16;

struct RiskVocabulary {
    std::vector<std::string> positions_array_path;  // Empty for the root.
    std::string instrument_id_field;
    std::string symbol_field;
    std::string segment_field;
    std::string buy_qty_field;
    std::string sell_qty_field;
    std::string net_qty_field;
    std::string buy_avg_field;
    std::string sell_avg_field;
    std::string net_avg_field;
    std::string realized_field;
    std::string unrealized_field;
    std::vector<std::string> available_path;
    std::vector<std::vector<std::string>> utilized_paths;
    std::optional<std::vector<std::string>> collateral_path;
    std::vector<std::pair<std::string, std::string>> positions_static_params;
    std::vector<std::pair<std::string, std::string>> balance_static_params;
    std::vector<std::pair<std::string, std::string>> day_positions_static_params;
    std::optional<std::string> client_id_param;
    std::vector<std::pair<std::string, std::vector<std::string>>> detail_paths;  // Label, path.
};

std::variant<RiskVocabulary, ConfigError> load_risk_vocabulary(const ConfigSource& source) noexcept;

// One row of the positions response. The instrument id and segment are used
// for contract mapping only and never shown.
struct RiskPosition {
    std::uint64_t instrument_id{0};
    std::string symbol;
    std::string segment;
    std::optional<std::int64_t> buy_qty;
    std::optional<std::int64_t> sell_qty;
    std::int64_t net_qty{0};
    std::optional<double> buy_avg;
    std::optional<double> sell_avg;
    std::optional<double> net_avg;
    std::optional<double> realized;
    std::optional<double> unrealized;
};

struct MarginSnapshot {
    double available{0.0};
    double utilized{0.0};
    std::optional<double> collateral;
    // The LT_RISK_BALANCE_DETAIL_PATHS figures, in order: label and value.
    std::vector<std::pair<std::string, std::optional<double>>> details;
};

// Numeric values may be reported; never change or reuse them.
enum class RiskParseErrorKind : std::uint8_t {
    MALFORMED = 0,  // Not strict JSON (RFC 8259), or a duplicate member.
    TOO_DEEP = 1,
    TOO_LARGE = 2,
    NOT_FOUND = 3,  // A required member or path is missing.
    WRONG_TYPE = 4,
    VALUE_INVALID = 5,  // A number out of range, or text that is not a number.
    TOO_MANY = 6,       // More than max_risk_positions rows.
    OUT_OF_MEMORY = 7,
};

std::string_view to_string(RiskParseErrorKind v) noexcept;

// `row` is the 0-based position row at fault, if any. Never carries text
// from the payload.
struct RiskParseError {
    RiskParseErrorKind kind;
    std::optional<std::size_t> row;
    std::string field{};  // The row's field that failed to convert, when known.

    friend bool operator==(const RiskParseError&, const RiskParseError&) = default;
};

// Numbers may be JSON numbers or strings holding a decimal number (the venue
// is not confirmed to use either). The instrument id (a non-negative integer
// up to max_master_id) and the net quantity (an integer) are required in
// every row; every other field is optional and a JSON null counts as absent.
// A row whose net quantity is 0 is kept (it may carry realized P&L).
std::variant<std::vector<RiskPosition>, RiskParseError>
parse_risk_positions(std::string_view body, const RiskVocabulary& vocabulary) noexcept;

// The available and utilized paths are required; the collateral path, if
// configured, is optional in the body.
std::variant<MarginSnapshot, RiskParseError>
parse_risk_margin(std::string_view body, const RiskVocabulary& vocabulary) noexcept;

// ---------------------------------------------------------------------------
// Spot (the local market-data recorder's health file)
// ---------------------------------------------------------------------------

inline constexpr std::chrono::seconds default_spot_max_age{30};

struct SpotReading {
    double spot{0.0};
    bool running{false};                       // "status" is "running".
    std::optional<std::int64_t> ltp_utc_ns;  // When the spot was observed.
};

// Reads "current_nifty_ltp" (a positive number), "status", and
// "current_nifty_ltp_utc_ns" (optional) from the health file. Strict JSON.
std::optional<SpotReading> parse_health_spot(std::string_view text) noexcept;

// Numeric values may be reported; never change or reuse them.
enum class SpotStatus : std::uint8_t {
    FRESH = 0,
    UNAVAILABLE = 1,   // No file, or no readable spot in it.
    NOT_RUNNING = 2,   // The recorder's status is not "running".
    STALE_FILE = 3,    // The file was last written longer ago than the limit.
    STALE_PRICE = 4,   // The spot itself was observed longer ago than the limit.
};

std::string_view to_string(SpotStatus v) noexcept;

// Analytics run only on FRESH. A missing price timestamp is judged on the
// file age alone.
SpotStatus classify_spot(const std::optional<SpotReading>& reading,
                         std::optional<std::chrono::seconds> file_age, std::int64_t now_utc_ns,
                         std::chrono::seconds max_age) noexcept;

// ---------------------------------------------------------------------------
// Portfolio analytics
// ---------------------------------------------------------------------------

inline constexpr std::array<double, 5> risk_spot_shocks{-0.02, -0.01, 0.0, 0.01, 0.02};
inline constexpr std::array<double, 3> risk_vol_shocks{-0.20, 0.0, 0.20};  // Relative to the IV.

// Open-position margin estimate (SPAN-style; not the exchange's SPAN file).
// Scenarios: spot moves of 0, +-1/3, +-2/3, +-1 x price_scan with the IV up
// and down by vol_scan (absolute), plus +-2 x price_scan at 35% weight. The
// scan risk is the worst portfolio loss (full Black-Scholes revaluation, same
// time to expiry). SPAN = max(scan risk, short_option_min x spot x short
// qty); exposure = exposure x spot x short qty. Total = SPAN + exposure.
struct MarginModel {
    double price_scan{0.06};
    double vol_scan{0.04};
    double exposure{0.02};
    double short_option_min{0.03};
};

struct RiskParameters {
    double rate{risk_default_rate};
    double vol{risk_default_iv};
    MarginModel margin;
};

// One position with its contract, if the masters resolve one, and its last
// traded price from the market-data feed, if one has arrived.
struct PositionInput {
    RiskPosition position;
    std::optional<MappedInstrument> contract;
    std::optional<double> ltp;
    std::optional<std::chrono::seconds> ltp_age;  // Since the price arrived.
};

// Where an unrealized P&L figure comes from.
enum class PnlSource : std::uint8_t {
    MARKET = 0,  // (last traded price - entry) x net quantity.
    BROKER = 1,  // The venue's unrealized figure (used only when not 0).
    MODEL = 2,   // (model price - entry) x net quantity: an estimate.
};

std::string_view to_string(PnlSource v) noexcept;

// The P&L of one position, computed by the dashboard. The venue's own P&L
// fields are not relied on: the venue may report them as 0.
struct PositionPnl {
    // The open position's average price: the sell average when net short,
    // the buy average when net long; the net average field if that side's
    // average is not given; none when flat.
    std::optional<double> entry;
    // The broker's realized figure when given and not 0; otherwise
    // min(buy qty, sell qty) x (sell avg - buy avg) when all four are given.
    std::optional<double> realized;
    // From the market price when there is one; else the venue's figure when
    // it is given and not 0; else the model estimate at the assumed IV.
    std::optional<double> unrealized;
    std::optional<PnlSource> source;
    bool unrealized_estimated{false};  // source is MODEL.
    // The price the unrealized figure stands on: the market price, or
    // entry + venue unrealized / net quantity.
    std::optional<double> implied_ltp;
    // Realized is the broker's figure (used when given and not 0); otherwise
    // it is computed from the fills.
    bool realized_from_broker{false};
    // min(buy qty, sell qty) x (sell avg - buy avg), when all four are given:
    // a cross-check of the broker's realized figure.
    std::optional<double> realized_fills;

    // Realized + unrealized, counting an absent part as 0; none if both are.
    [[nodiscard]] std::optional<double> total() const noexcept;
};

// `model_price` is the per-unit model value, if the contract was modelled;
// `market_price` the last traded price, if one has arrived.
PositionPnl position_pnl(const RiskPosition& p, std::optional<double> model_price,
                         std::optional<double> market_price = std::nullopt) noexcept;

struct PositionRisk {
    std::optional<double> years;  // Time to expiry.
    std::optional<OptionGreeks> unit;  // Per unit.
    // Position level: net quantity x the per-unit value.
    double delta{0.0};
    double gamma{0.0};
    double theta_per_day{0.0};
    double vega_per_pct{0.0};
    // Same as pnl.implied_ltp (kept for the frame).
    std::optional<double> implied_ltp;
    PositionPnl pnl;
    // 2026-11-01: the IV this leg's Greeks, stress and margin use: its own implied
    // vol from the live price when there is one (iv_from_market), else the assumed IV.
    std::optional<double> iv;
    bool iv_from_market{false};
};

using StressGrid = std::array<std::array<double, risk_spot_shocks.size()>, risk_vol_shocks.size()>;

// The margin the open positions need, estimated (see MarginModel).
struct MarginEstimate {
    double scan_risk{0.0};
    double short_option_minimum{0.0};
    double span{0.0};      // max(scan_risk, short_option_minimum)
    double exposure{0.0};
    double total{0.0};     // span + exposure
    std::int64_t short_qty{0};  // Units sold (net short), all legs.
    // Open positions left out (no contract or no model value): the estimate
    // is then too low.
    std::size_t unmodelled{0};
};

// Open positions only; 0 for a flat book.
MarginEstimate estimate_margin(std::span<const PositionInput> inputs, std::span<const PositionRisk> risk,
                               double spot, const RiskParameters& p) noexcept;

struct PortfolioRisk {
    std::vector<PositionRisk> positions;  // Same order as the input.
    double net_delta{0.0};
    double net_gamma{0.0};
    double net_theta_per_day{0.0};
    double net_vega_per_pct{0.0};
    double var95{0.0};
    double var99{0.0};
    // P&L change [vol shock][spot shock] from the model value at (spot, vol).
    StressGrid stress{};
    double worst_case_loss{0.0};  // max(0, -min(stress)).
    double realized_total{0.0};
    double unrealized_total{0.0};
    // Some unrealized figure is a model estimate, not the venue's.
    bool unrealized_estimated{false};
    std::size_t open_positions{0};    // Net quantity not 0.
    std::size_t closed_positions{0};  // Net quantity 0 (they use no margin).
    [[nodiscard]] double total_pnl() const noexcept { return realized_total + unrealized_total; }
    // Open positions (net quantity not 0) left out of the Greeks because no
    // contract was resolved or the model refused the inputs.
    std::size_t unresolved{0};
    // Resolved positions whose net quantity is not a whole number of lots: a
    // sign that the venue reports quantity in another unit (the Greeks would
    // then be off by the lot size). Shown as a warning; still modelled.
    std::size_t lot_mismatch{0};
    MarginEstimate margin;  // The open positions' margin, estimated.
    [[nodiscard]] bool complete() const noexcept { return unresolved == 0; }
    // 2026-11-01: open legs whose Greeks use their own market IV / the assumed IV.
    std::size_t iv_market_legs{0};
    std::size_t iv_assumed_legs{0};
    // 2026-11-01: open calls and puts (resolved contracts): legs, and lots short / long.
    std::size_t call_legs{0};
    std::size_t put_legs{0};
    std::int64_t call_lots_short{0};
    std::int64_t call_lots_long{0};
    std::int64_t put_lots_short{0};
    std::int64_t put_lots_long{0};
};

// Book-level P&L, computed with or without a fresh spot (the per-position
// figures of `risk` when given, else without a model price).
struct PnlTotals {
    double realized{0.0};
    double unrealized{0.0};
    bool unrealized_estimated{false};
    bool any_realized_from_broker{false};
    std::size_t open_positions{0};
    std::size_t closed_positions{0};
    [[nodiscard]] double total() const noexcept { return realized + unrealized; }
};

PnlTotals pnl_totals(std::span<const PositionInput> inputs, const std::optional<PortfolioRisk>& risk) noexcept;

// Delta-normal 1-day VaR: z x |net delta| x spot x vol / sqrt(252).
double delta_normal_var(double net_delta, double spot, double vol, double z) noexcept;

// Every option position revalued at spot x (1 + ds) and vol x (1 + dv).
StressGrid stress_grid(std::span<const PositionInput> inputs, std::span<const PositionRisk> risk,
                       double spot, const RiskParameters& p) noexcept;

PortfolioRisk compute_portfolio_risk(std::span<const PositionInput> inputs, double spot,
                                     std::int64_t now_utc_seconds,
                                     const RiskParameters& p) noexcept;

enum class MarginStatus : std::uint8_t {
    NORMAL = 0,    // Below 70%.
    WARNING = 1,   // 70% to 85% inclusive.
    CRITICAL = 2,  // Above 85%.
    UNKNOWN = 3,   // No margin data, or a total that is not positive.
};

std::string_view to_string(MarginStatus v) noexcept;

struct MarginUtilization {
    std::optional<double> total;  // available + utilized
    std::optional<double> pct;    // utilized / total x 100
    MarginStatus status{MarginStatus::UNKNOWN};
};

MarginStatus classify_margin_pct(double pct) noexcept;
MarginUtilization margin_utilization(const MarginSnapshot& m) noexcept;

// `used` of `capital` (the broker's available margin): total = capital,
// pct = used / capital x 100. UNKNOWN when capital is not positive.
MarginUtilization margin_utilization(double used, double capital) noexcept;

// ---------------------------------------------------------------------------
// Fetching (read-only)
// ---------------------------------------------------------------------------

// Numeric values may be reported; never change or reuse them.
enum class RiskFetchErrorKind : std::uint8_t {
    REQUEST_COMPOSITION_FAILED = 0,
    TRANSPORT_NOT_SENT = 1,
    TRANSPORT_OUTCOME_UNKNOWN = 2,
    HTTP_STATUS_UNEXPECTED = 3,
    BODY_INVALID = 4,  // See `parse`.
    OUT_OF_MEMORY = 5,
};

std::string_view to_string(RiskFetchErrorKind v) noexcept;

struct RiskFetchError {
    RiskFetchErrorKind kind;
    std::optional<std::uint16_t> http_status;
    std::optional<RiskParseError> parse;
};

struct RiskPlan {
    std::string session_target;    // Base URI + session path.
    std::string positions_target;  // Base URI + positions path + query.
    std::string balance_target;    // Base URI + balance path + query.
    std::string day_positions_target;  // Intraday view; empty without --day-html-out.
    DrillRestVocabulary session_vocabulary;
    RiskVocabulary vocabulary;
};

// Transport operation keys (telemetry; not wire values).
inline constexpr std::string_view risk_operation_session = "risk_session";
inline constexpr std::string_view risk_operation_positions = "risk_positions";
inline constexpr std::string_view risk_operation_balance = "risk_balance";

template <typename T>
struct RiskFetchResult {
    std::variant<T, RiskFetchError> value;
    std::chrono::milliseconds latency{0};
};

class RiskDashboard {
  public:
    // The session POST. The token is held as a Credential.
    static RiskFetchResult<Credential> login(const RiskPlan& plan,
                                             trading_platform::adapters::HttpTransportPort& rest,
                                             const DrillRestCredentials& credentials,
                                             DrillClock& clock) noexcept;

    // GETs with the token in the injected header.
    static RiskFetchResult<std::vector<RiskPosition>>
    fetch_positions(const RiskPlan& plan, trading_platform::adapters::HttpTransportPort& rest,
                    const Credential& token, DrillClock& clock) noexcept;
    static RiskFetchResult<MarginSnapshot>
    fetch_margin(const RiskPlan& plan, trading_platform::adapters::HttpTransportPort& rest,
                 const Credential& token, DrillClock& clock) noexcept;

    // --list-fields: a GET of the positions (or, with `balance`, the balance)
    // target, reduced to list_json_fields(). No value is kept.
    static RiskFetchResult<std::vector<std::string>>
    fetch_field_list(const RiskPlan& plan, trading_platform::adapters::HttpTransportPort& rest,
                     const Credential& token, DrillClock& clock, bool balance) noexcept;

  private:
    // A GET of `target` with the token header; the body is handed to `read`
    // and then wiped.
    template <typename T, typename Read>
    static RiskFetchResult<T> get(std::string_view operation, const std::string& target,
                                  const RiskPlan& plan,
                                  trading_platform::adapters::HttpTransportPort& rest,
                                  const Credential& token, DrillClock& clock, Read read) noexcept;
};

// "<base><path>[?name=value&...]" with the static parameters, then the client
// id parameter if given. Names and values are protocol identifiers or a
// client id ([A-Za-z0-9_-]), so nothing needs escaping. nullopt if the result
// is not an https URI of the base origin under the base path.
std::optional<std::string>
compose_risk_target(const RestConfig& config, std::string_view base, std::string_view path,
                    std::span<const std::pair<std::string, std::string>> static_params,
                    const std::optional<std::string>& client_id_param,
                    const std::optional<std::string>& client_id);

// The field names of a response, for choosing the vocabulary (--list-fields):
// one "path type" line per member, arrays shown by their first element as
// "name.0". Types are object, array, number, string, numeric-string, bool,
// and null. No value is ever kept.
std::variant<std::vector<std::string>, RiskParseError> list_json_fields(std::string_view body) noexcept;

// ---------------------------------------------------------------------------
// Market prices (the DhanHQ feed; core dhan_feed_wire hypotheses, UNCONFIRMED)
// ---------------------------------------------------------------------------

struct FeedPrice {
    std::uint8_t exchange_segment{0};
    std::int32_t security_id{0};
    double last_price{0.0};

    friend bool operator==(const FeedPrice&, const FeedPrice&) = default;
};

// The last traded price of a Ticker, Quote, or Full packet: binary32 rupees
// at the last-price offset, finite and positive. nullopt for any other code
// or a packet shorter than its kind's size.
std::optional<FeedPrice> read_feed_price(std::span<const std::uint8_t> bytes) noexcept;

// The reason code of a venue Disconnect packet (code 50), if `bytes` is one.
std::optional<std::uint16_t> read_feed_disconnect(std::span<const std::uint8_t> bytes) noexcept;

// A short meaning of a venue disconnect reason (unconfirmed vocabulary).
std::string_view feed_disconnect_meaning(std::uint16_t reason) noexcept;

// Reasons that no reconnect can fix (authentication, entitlement, the
// connection limit): the dashboard stops reopening the feed.
bool feed_disconnect_is_fatal(std::uint16_t reason) noexcept;

// The recorder's price snapshot (--ltp-file, dhan_recorder
// state/ltp_snapshot.json, schema "dhan_ltp_snapshot/1"): the last traded
// price of every instrument the recorder receives, keyed by (exchange segment,
// security id). Strict JSON.
struct RecorderPrice {
    double ltp{0.0};
    std::int64_t receive_utc_ns{0};
};
struct RecorderSnapshot {
    std::int64_t written_utc_ns{0};
    std::map<std::pair<std::uint8_t, std::int64_t>, RecorderPrice> prices;
};
std::optional<RecorderSnapshot> parse_recorder_snapshot(std::string_view text) noexcept;

// A snapshot written longer ago than this is not used (the recorder writes
// one every second).
inline constexpr std::chrono::seconds recorder_snapshot_max_age{10};
// The recorder's exchange segment code of NIFTY options (NSE_FNO).
inline constexpr std::uint8_t recorder_option_segment = 2;

// The live price source's state, for the frame.
struct FeedView {
    // Prices come from the recorder's snapshot file, not a feed connection.
    bool recorder{false};
    std::optional<std::chrono::seconds> snapshot_age;  // Recorder only.
    bool connected{false};  // Recorder: the snapshot is fresh.
    std::size_t subscribed{0};  // Open positions subscribed.
    std::size_t priced{0};      // Of those, with a price.
    std::uint64_t disconnects{0};
    std::optional<std::uint16_t> last_reason;  // The venue's last disconnect reason.
    bool halted{false};  // Stopped reopening after a fatal reason.
};

// ---------------------------------------------------------------------------
// Console frame
// ---------------------------------------------------------------------------

struct RiskFetchStatus {
    bool ok{false};
    std::optional<RiskFetchError> error;
    std::optional<std::uint16_t> http_status;
    std::chrono::milliseconds latency{0};
    std::optional<std::int64_t> data_utc_seconds;  // When the shown data was fetched.
};

struct DashboardView {
    std::int64_t now_utc_seconds{0};
    std::uint64_t refresh{0};
    SpotStatus spot_status{SpotStatus::UNAVAILABLE};
    std::optional<double> spot;
    double strike_step{50.0};
    RiskParameters parameters;
    std::vector<PositionInput> inputs;
    std::optional<PortfolioRisk> risk;  // Only with a FRESH spot.
    std::optional<MarginSnapshot> margin;
    RiskFetchStatus positions_status;
    RiskFetchStatus margin_status;
    std::optional<FeedView> feed;  // With --ltp-file or --feed-uri.
    bool ansi{true};
    bool stopped{false};  // The final page after the loop ends (HTML only).
    std::string title{"Live Risk Surveillance"};                // HTML heading.
    std::vector<std::pair<std::string, std::string>> links;    // HTML page toggle: label, relative href (empty = this page).
};

// The whole frame, ending in a newline; with `ansi` it starts by clearing the
// screen and uses colours for the status fields.
std::string render_dashboard(const DashboardView& view);

// The same view as one self-contained HTML page (LIVE-TR-007 HTML view):
// inline CSS only, no script, no external resource (its Content-Security-
// Policy forbids every load), every venue text HTML-escaped. While running it
// reloads itself every `refresh_seconds`; a `stopped` page does not reload.
std::string render_dashboard_html(const DashboardView& view, std::uint32_t refresh_seconds);

// ---------------------------------------------------------------------------
// Command line
// ---------------------------------------------------------------------------

inline constexpr std::string_view flag_execute_dashboard = "--execute-dashboard";
inline constexpr std::string_view flag_positions_path = "--positions-path";
inline constexpr std::string_view flag_balance_path = "--balance-path";
inline constexpr std::string_view flag_dealer_client_id = "--dealer-client-id";
// The account whose balance (margin) is fetched, when it differs from the
// positions' --dealer-client-id (for example a sub-account under a parent
// dealer code). Defaults to --dealer-client-id.
inline constexpr std::string_view flag_balance_client_id = "--balance-client-id";
inline constexpr std::string_view flag_iv = "--iv";              // Fraction, e.g. 0.135
inline constexpr std::string_view flag_rate = "--rate";          // Fraction, e.g. 0.065
inline constexpr std::string_view flag_refresh_seconds = "--refresh-seconds";
inline constexpr std::string_view flag_spot_max_age_s = "--spot-max-age-s";
inline constexpr std::string_view flag_strike_step = "--strike-step";  // Rupees
inline constexpr std::string_view flag_max_refreshes = "--max-refreshes";
inline constexpr std::string_view flag_no_ansi = "--no-ansi";
// A local file (.html or .htm) rewritten every refresh with the HTML view. It
// holds account data: keep it outside both repositories.
inline constexpr std::string_view flag_html_out = "--html-out";
// A second page with the intraday positions (LT_RISK_DAY_POSITIONS_STATIC_PARAMS),
// fetched in the same session; both pages link to each other.
inline constexpr std::string_view flag_day_html_out = "--day-html-out";
// A page written by another process (the strategy P&L page); with --html-out,
// every dashboard page gets a "Strategy P&L" tab linking to its file name.
inline constexpr std::string_view flag_pnl_html = "--pnl-html";
// Live option prices: the DhanHQ feed URI (wss). Needs the LT_DHAN_* feed
// vocabulary, LT_RISK_FEED_SEGMENT, and the RISK_FEED_* credentials.
// --feed-uri is shared with the handshake drill.
// Live option prices from the recorder's snapshot file (preferred; no feed
// connection of its own). Takes precedence over --feed-uri.
inline constexpr std::string_view flag_ltp_file = "--ltp-file";
// Prints the field names of one positions and one balance response, then
// exits (no value is printed).
inline constexpr std::string_view flag_list_fields = "--list-fields";
// --auth-id, --rest-base-uri, and --session-path are shared with the
// handshake drill; --dhan-master, --xts-master, and --spot-file with the
// strategy drill.

inline constexpr std::size_t max_client_id_size = 32;
inline constexpr std::uint32_t default_refresh_seconds = 2;
inline constexpr std::uint32_t min_refresh_seconds = 1;
inline constexpr std::uint32_t max_refresh_seconds = 60;
inline constexpr double min_risk_iv = 0.01;
inline constexpr double max_risk_iv = 2.0;
inline constexpr double max_risk_rate = 0.25;

struct RiskOptions {
    bool execute{false};
    bool ansi{true};
    std::optional<std::string> auth_id;
    std::optional<std::string> rest_base_uri;
    std::optional<std::string> session_path;
    std::optional<std::string> positions_path;
    std::optional<std::string> balance_path;
    std::optional<std::string> dealer_client_id;
    std::optional<std::string> balance_client_id;
    std::optional<std::string> dhan_master;
    std::optional<std::string> xts_master;
    std::optional<std::string> spot_file;
    RiskParameters parameters;
    std::uint32_t refresh_seconds{default_refresh_seconds};
    std::chrono::seconds spot_max_age{default_spot_max_age};
    double strike_step{50.0};
    std::optional<std::uint64_t> max_refreshes;
    std::optional<std::string> html_out;
    std::optional<std::string> day_html_out;
    std::optional<std::string> pnl_html;
    std::optional<std::string> feed_uri;
    std::optional<std::string> ltp_file;
    bool list_fields{false};
    // The --LT_KEY=value arguments, plus the base URI under key_rest_base_uri.
    MapConfigSource config;
};

// 1..max_client_id_size of [A-Za-z0-9_-].
bool is_valid_client_id(std::string_view id) noexcept;

// Parses the arguments after the program name, with the refusals of
// parse_drill_arguments(). Required: --rest-base-uri, --session-path,
// --positions-path, --balance-path, --dhan-master, --xts-master, --spot-file
// (INCOMPLETE names the first missing one). Checks each value's form and
// range, not the guard. Any flag that names an order operation is unknown.
std::variant<RiskOptions, DrillArgFailure>
parse_risk_arguments(std::span<const std::string_view> args) noexcept;

// nullopt only if both --execute-dashboard and a valid --auth-id were given.
std::optional<DrillGuardRefusal> check_risk_guard(const RiskOptions& options) noexcept;

// ---------------------------------------------------------------------------
// Command-line driver
// ---------------------------------------------------------------------------

inline constexpr int risk_exit_stopped = 0;        // Stopped by the operator or --max-refreshes.
inline constexpr int risk_exit_session_failed = 1;  // The login failed.
inline constexpr int risk_exit_refused = 2;         // Usage, guard, or argument refusal.
inline constexpr int risk_exit_setup_failed = 3;    // Configuration, file, credential, start-up.

// The feed credentials are read only with --feed-uri.
inline constexpr DrillCredentialNames risk_credential_names{
    "RISK_REST_APP_KEY", "RISK_REST_SECRET_KEY", "RISK_FEED_TOKEN", "RISK_FEED_CLIENT_ID"};

struct SpotFile {
    std::string content;
    std::optional<std::chrono::seconds> age;  // Since the last write.
};

class RiskEnvironment {
  public:
    virtual ~RiskEnvironment() = default;
    // LT_ keys from the process environment (below the command line).
    [[nodiscard]] virtual const ConfigSource& configuration() noexcept = 0;
    virtual std::variant<DrillRestCredentials, DrillCredentialFailure>
    take_rest_credentials() noexcept = 0;
    virtual std::variant<std::unique_ptr<trading_platform::adapters::HttpTransportPort>,
                         StartupError>
    make_rest_transport(const RestConfig& config) noexcept = 0;
    virtual std::variant<WinDhanFeedTransport::Credentials, DrillCredentialFailure>
    take_feed_credentials() noexcept = 0;
    virtual std::variant<std::unique_ptr<trading_platform::adapters::DhanFeedTransportPort>,
                         StartupError>
    make_feed_transport(const StreamConfig& config, DhanVocabulary vocabulary,
                        WinDhanFeedTransport::Credentials credentials) noexcept = 0;
    // The whole file, at most max_master_bytes.
    virtual std::variant<std::string, MasterFileError>
    read_master(std::string_view path) noexcept = 0;
    virtual std::optional<SpotFile> read_spot_file(std::string_view path) noexcept = 0;
    // Wall clock, nanoseconds since the Unix epoch (UTC).
    [[nodiscard]] virtual std::int64_t now_utc_ns() noexcept = 0;
    virtual DrillClock& clock() noexcept = 0;
    // Waits up to `d`; true if the operator asked to stop (q or Ctrl+C).
    virtual bool wait_for_stop(std::chrono::milliseconds d) noexcept = 0;
    virtual void present(std::string_view frame) noexcept = 0;  // The console frame.
    // Replaces the file at `path` with `content` as a whole (no reader sees a
    // partial page). False on failure.
    virtual bool write_snapshot(std::string_view path, std::string_view content) noexcept = 0;
    virtual void err(std::string_view line) noexcept = 0;       // Usage and refusals.

  protected:
    RiskEnvironment() = default;
    RiskEnvironment(const RiskEnvironment&) = default;
    RiskEnvironment& operator=(const RiskEnvironment&) = default;
};

std::string_view risk_usage() noexcept;

// Parse, guard, configuration, masters, credentials, transport, login, then
// the refresh loop. Returns one of the risk_exit_* codes.
int run_risk_dashboard_cli(std::span<const std::string_view> args,
                           RiskEnvironment& environment) noexcept;

}  // namespace live_transport
