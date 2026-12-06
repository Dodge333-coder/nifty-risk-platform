#pragma once

// XTS session gateway (Human Owner design approval 2026-10-07).
//
// One XTS Interactive API key gives one live session: a new login silently
// invalidates the previous token (proven 2026-10-07). The gateway is the only
// process that logs in. Strategy binaries and the dashboard reach the broker
// through it over a local named pipe; their HttpTransportPort is a
// GatewayClientTransport, so their trading logic is unchanged.
//
// Gateway rules:
//  1. A client's session POST is answered locally with a client handle in
//     place of the broker token (the request body is never forwarded or
//     read). A client's session DELETE (logout) is answered locally and never
//     forwarded: it would end everyone's session.
//  2. Every other request must carry a known handle in the auth header; the
//     gateway swaps it for the real token and forwards it. An unknown handle
//     is answered 401 locally. Only targets under the configured base are
//     forwarded.
//  3. Broker calls go out one at a time (one upstream transport, one mutex),
//     paced per class by a minimum interval (orders, reads). A call that
//     cannot be paced within the queue limit fails NOT_SENT.
//  4. Order-book GETs are served from a shared cache no older than the cache
//     age; one broker poll serves every client.
//  5. An auth failure (configured statuses) triggers one re-login (at most
//     one per re-login interval). Then only an idempotent request (GET,
//     DELETE) is retried once. A POST/PUT that met an auth failure is returned
//     as is (the broker refused it; it was not placed) and never resent.
//  6. One audit line per broker call: client label (the operation prefix),
//     class, HTTP status or failure, latency. No token, handle, key, body, or
//     order id is ever logged.
//
// Frame protocol (pipe, both directions): u32 little-endian payload length,
// then the payload. Payload fields are u32-length-prefixed byte strings.
//   request : "Q1", operation, method (one byte as a string), target,
//             header count (decimal), name, value, ..., body
//   response: "R1", "OK", status (decimal), header count, name, value, ...,
//             body   |   "R1", "FAIL", failure (decimal)
//
// Nothing here throws.

#include <live_transport/credential.hpp>
#include <live_transport/handshake_drill.hpp>
#include <live_transport/strategy_drill.hpp>
#include <live_transport/transport_config.hpp>

#include <trading_platform/adapters/http_transport_port.hpp>

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <variant>
#include <vector>

namespace live_transport {

inline constexpr std::uint32_t gateway_max_frame_bytes = 8U * 1024U * 1024U;
inline constexpr std::wstring_view gateway_default_pipe_name = L"\\\\.\\pipe\\xts_gateway";

// ---------------------------------------------------------------------------
// Frames
// ---------------------------------------------------------------------------

std::string encode_gateway_request(const trading_platform::adapters::HttpRequest& request);
std::optional<trading_platform::adapters::HttpRequest>
decode_gateway_request(std::string_view payload) noexcept;

std::string encode_gateway_result(const trading_platform::adapters::HttpResult& result);
std::optional<trading_platform::adapters::HttpResult>
decode_gateway_result(std::string_view payload) noexcept;

// A connected byte stream that carries whole payloads (the length prefix is
// the channel's business).
class FrameChannel {
  public:
    virtual ~FrameChannel() = default;
    // false: nothing (or not all) was written.
    virtual bool write_frame(std::string_view payload) noexcept = 0;
    // nullopt: no whole frame within the channel's timeout, or broken.
    virtual std::optional<std::string> read_frame() noexcept = 0;

  protected:
    FrameChannel() = default;
};

// ---------------------------------------------------------------------------
// Client transport (used by strategy binaries in gateway mode)
// ---------------------------------------------------------------------------

using FrameChannelFactory = std::function<std::unique_ptr<FrameChannel>()>;

// Sends each request over a channel, opening one (again) when needed.
// - No channel, or the request never written: NOT_SENT.
// - Written but no valid response: OUTCOME_UNKNOWN (the channel is dropped).
// - The body of a request whose operation ends in "_session" is never sent
//   (the gateway does not need a client's credentials).
class GatewayClientTransport final : public trading_platform::adapters::HttpTransportPort {
  public:
    explicit GatewayClientTransport(FrameChannelFactory factory) noexcept;
    [[nodiscard]] trading_platform::adapters::HttpResult
    send(const trading_platform::adapters::HttpRequest& request) noexcept override;

  private:
    FrameChannelFactory factory_;
    std::unique_ptr<FrameChannel> channel_;
};

// ---------------------------------------------------------------------------
// Gateway core
// ---------------------------------------------------------------------------

inline constexpr std::string_view key_gateway_auth_fail_statuses = "LT_GW_AUTH_FAIL_STATUSES";
inline constexpr std::string_view key_gateway_book_cache_ms = "LT_GW_BOOK_CACHE_MS";
inline constexpr std::string_view key_gateway_order_interval_ms = "LT_GW_ORDER_INTERVAL_MS";
inline constexpr std::string_view key_gateway_read_interval_ms = "LT_GW_READ_INTERVAL_MS";
inline constexpr std::string_view key_gateway_queue_limit_ms = "LT_GW_QUEUE_LIMIT_MS";
inline constexpr std::string_view key_gateway_relogin_interval_ms = "LT_GW_RELOGIN_INTERVAL_MS";

// ---------------------------------------------------------------------------
// Account limit: combined daily MTM loss cap
// ---------------------------------------------------------------------------
//
// Every check (the binary calls check_risk() every few seconds) reads the
// broker's day-wise positions through the gateway's own session and computes
// the day MTM the way the terminal shows it (before charges):
//     sum over positions of  sell_qty x sell_avg - buy_qty x buy_avg + net_qty x LTP
// with LTP from the price snapshot (no older than the stale limit); a position
// without a fresh LTP uses the broker's realized + unrealized figures instead.
// At MTM <= -cap the switch trips, latched for the day (also by trip(), the
// manual kill):
//   1. the kill file is written: {"date":"YYYY-MM-DD","reason":...}; every
//      strategy squares off its own positions when it sees today's date there,
//      and launchers refuse to start;
//   2. from then on an order is forwarded only if it CLOSES: it must reduce the
//      broker's net position in that instrument (read fresh, per order) and
//      not cross zero. Opening orders are answered 403 locally.
// Positions nobody owns (manual trades) are counted in the MTM but never
// closed by the gateway.

// Flatten (squares off every position on the account). Optional (LT_GW_FLATTEN=ON). From `grace` after a trip (cap,
// profit lock, or a kill file) every check also:
//   1. reads the net-wise positions and a fresh order book;
//   2. for each instrument still open whose net quantity is unchanged since the
//      previous check and which has no working order: places one closing limit
//      (LTP -/+ max(buffer_pct of LTP, buffer_min), on the tick) of at most
//      max_qty, in the strategies' own order vocabulary, tagged GWF...;
//   3. cancels its own order still working after `reprice` (re-placed at a fresh
//      price on a later check).
// Rows of another product or segment, or with no fresh LTP, are never touched:
// ALERT=CANNOT_FLATTEN. While a GWF order works on an instrument, client orders
// on it are refused (so the two closes cannot cross zero together).
inline constexpr std::string_view gateway_flatten_tag_prefix = "GWF";

struct GatewayFlattenConfig {
    StrategyPlan orders;  // place_target, cancel_target, LT_STRATEGY_* vocabulary.
    std::string field_product;  // Position row members.
    std::string field_segment;
    std::string product_value;  // Only rows of this product and segment are closed.
    std::string segment_value;
    std::string book_instrument_field;
    std::chrono::seconds grace{20};
    std::chrono::seconds reprice{15};
    std::uint64_t max_qty{1755};
    std::uint64_t buffer_pct{10};
    std::uint64_t buffer_min_paise{500};
    std::uint64_t tick_paise{5};
};

// The closing limit (pure): LTP plus (buy) or minus (sell) max(buffer_pct of
// LTP, buffer_min), buy rounded up and sell down to the tick, sell never below
// one tick.
std::uint64_t gateway_flatten_limit_paise(std::uint64_t ltp_paise, bool buy,
                                          const GatewayFlattenConfig& config) noexcept;

// Margin bands (optional). The loss cap and the profit lock both
// follow the margin in use, read from the broker's balance on every check: the
// highest band whose `from` the margin reaches sets both; below the first band the
// configured LT_GW_RISK_LOSS_CAP / LT_GW_RISK_PROFIT_LOCK apply. The balance is
// read every 30 s by default; the limits are recomputed against the
// MTM on every check. A higher band
// applies at once. A lower band never trips the switch by itself: while the day's
// loss (or profit) is already past the lower limit, that limit holds at
// loss + buffer and only tightens as the loss shrinks, down to the band's limit.
// Margin unread: the last band read stays (none read yet: the configured limits).
struct GatewayLimitBand {
    std::int64_t from_margin_paise{0};
    std::int64_t limit_paise{0};
};

struct GatewayLimits {
    std::int64_t cap_paise{0};
    std::int64_t lock_paise{0};  // 0 = profit lock off.
    friend bool operator==(const GatewayLimits&, const GatewayLimits&) = default;
};

struct GatewayRiskConfig;

// The band's limits for a margin figure (pure); the configured limits for none.
GatewayLimits gateway_band_limits(const GatewayRiskConfig& config,
                                  std::optional<std::int64_t> margin_used_paise) noexcept;

// The limits in force after this check (pure): `band` when it is not lower than
// `current`; else each side tightens toward the band but never below the day's
// loss (profit) + buffer. Unknown MTM: a lower band waits.
GatewayLimits gateway_next_limits(GatewayLimits current, GatewayLimits band,
                                  std::optional<std::int64_t> mtm_paise,
                                  std::int64_t buffer_paise) noexcept;

struct GatewayRiskConfig {
    std::string positions_target;  // Day-wise positions (full target, with query).
    std::string net_positions_target;  // Net-wise positions: what an order can close.
    std::vector<std::string> positions_array_path;
    std::string field_instrument, field_buy_qty, field_sell_qty, field_buy_avg, field_sell_avg,
        field_net_qty, field_realized, field_unrealized;
    // Optional (both or neither): the row's traded values in rupees. When present they give
    // the fills figure exactly (sell value - buy value), instead of qty x average.
    std::string field_buy_amount, field_sell_amount;
    std::string place_target;  // Order placement (POST).
    std::vector<std::string> place_instrument_path, place_side_path, place_quantity_path;
    std::string side_buy_value;
    // Illustrative default; production values are supplied at run time and are not published.
    std::int64_t loss_cap_paise{1000000};  // Rs 10,000
    std::int64_t profit_lock_paise{0};     // 0 = off; else trip at day MTM >= +lock.
    std::string kill_file;
    std::string ltp_file;
    std::chrono::seconds ltp_stale_limit{30};
    // Margin bands (see above); empty balance_target = off.
    std::string balance_target;  // Full target, with query.
    std::vector<std::string> margin_used_path;
    std::vector<GatewayLimitBand> margin_bands;   // Ascending margin and limit.
    std::int64_t band_drop_buffer_paise{200000};  // Rs 2,000
    std::chrono::seconds margin_read_interval{30};  // Balance read at most this often.
    std::optional<GatewayFlattenConfig> flatten;  // None: the gateway never places orders.
};

struct GatewayRiskIo {
    std::function<std::optional<std::string>(std::string_view path)> read_file;
    std::function<bool(std::string_view path, std::string_view content)> write_file;
    std::function<std::string()> today;  // YYYY-MM-DD (local)
    std::function<std::uint64_t()> utc_now_ns;
};

// 2026-10-15: a limit (cap / lock) acts only after this many consecutive checks past it (5 s apart), and an
// unpriced open leg is valued at the broker's figure only once it has stayed unpriced this many checks.
inline constexpr std::uint32_t gateway_confirm_checks = 2;
inline constexpr std::uint32_t gateway_unpriced_checks = 3;

struct GatewayRiskStatus {
    bool positions_read{false};
    std::optional<std::int64_t> mtm_paise;
    std::size_t open_positions{0};
    std::size_t priced_from_ltp{0};
    bool limits_checked{false};  // 2026-10-15: false when an open leg was unpriced (transient) or the read failed.
    bool tripped{false};
    std::optional<std::int64_t> margin_used_paise;  // Last margin read (bands on).
    GatewayLimits limits;                           // In force for this check.
};

// One day-wise position row as read from the broker (rupee figures as text).
struct GatewayPositionRow {
    std::uint64_t instrument{0};
    std::int64_t net_qty{0};
    std::optional<std::int64_t> mtm_paise_from_fills_and_ltp;  // When an LTP was used.
    std::optional<std::int64_t> broker_mtm_paise;              // realized + unrealized.
    std::string product;  // Read only when flatten is configured.
    std::string segment;
};

// Day MTM in paise from the rows (pure; see above). nullopt when a row has
// neither an LTP-based figure nor broker figures.
std::optional<std::int64_t> gateway_day_mtm(std::span<const GatewayPositionRow> rows) noexcept;

struct GatewayConfig {
    std::string base;            // Every forwarded target starts with it.
    std::string session_target;  // base + session path.
    std::string book_target;     // base + order-book path (cached GET).
    DrillRestVocabulary vocabulary;
    std::set<std::uint16_t> auth_fail_statuses{400, 401, 403};
    std::chrono::milliseconds book_cache{900};
    std::chrono::milliseconds order_interval{125};  // <= 8 order calls per second
    std::chrono::milliseconds read_interval{200};   // <= 5 reads per second
    std::chrono::milliseconds queue_limit{3000};
    std::chrono::milliseconds relogin_interval{10000};
    std::optional<GatewayRiskConfig> risk;  // Account limit; none = not enforced.
    // Client handles issued today, kept across a watchdog restart so running
    // strategies keep trading (first line: the date). Empty: memory only.
    std::string handles_file;
};

// Request classes (audit and pacing).
enum class GatewayCall : std::uint8_t {
    LOGIN_LOCAL = 0,
    LOGOUT_LOCAL = 1,
    BOOK = 2,
    READ = 3,   // Other GET.
    ORDER = 4,  // POST / PUT / DELETE.
    REFUSED_LOCAL = 5,
};

std::string_view to_string(GatewayCall v) noexcept;

struct GatewayStats {
    std::uint64_t broker_logins{0};
    std::uint64_t broker_calls{0};
    std::uint64_t book_cache_hits{0};
    std::uint64_t retries{0};
    std::uint64_t local_refusals{0};
};

class XtsGateway {
  public:
    using LogLine = std::function<void(std::string_view)>;

    // `upstream` is the only broker transport (WinHTTP in the binary).
    XtsGateway(GatewayConfig config, trading_platform::adapters::HttpTransportPort& upstream,
               DrillRestCredentials credentials, DrillClock& clock, LogLine log,
               std::uint64_t handle_seed) noexcept;

    // Logs in to the broker (also done lazily by handle()). Thread-safe.
    bool login() noexcept;

    // One client request. Thread-safe (serialised).
    trading_platform::adapters::HttpResult
    handle(const trading_platform::adapters::HttpRequest& request) noexcept;

    [[nodiscard]] GatewayStats stats() const noexcept;
    [[nodiscard]] bool logged_in() const noexcept;

    // Files and clocks for the account limit and the handles file; loads
    // today's handles. Thread-safe.
    void set_risk_io(GatewayRiskIo io) noexcept;
    GatewayRiskStatus check_risk() noexcept;
    // Manual kill (or the cap): latch, write the kill file. Thread-safe.
    bool trip(std::string_view reason) noexcept;
    [[nodiscard]] bool tripped() const noexcept;

  private:
    struct PositionsRead {
        std::vector<GatewayPositionRow> rows;
        std::map<std::uint64_t, std::int64_t> net;  // instrument -> net qty
    };
    std::optional<PositionsRead> read_positions_locked(const std::string& target);
    std::optional<std::int64_t> read_margin_used_locked();
    [[nodiscard]] GatewayLimits limits_locked() const noexcept;
    bool trip_locked(std::string_view reason, std::optional<std::int64_t> mtm_paise);
    bool kill_file_says_today_locked();
    void save_handles_locked();
    // After a trip: true when the order only reduces the position it touches.
    bool order_is_closing_locked(const trading_platform::adapters::HttpRequest& request);
    void flatten_locked();
    trading_platform::adapters::HttpResult handle_locked(
        const trading_platform::adapters::HttpRequest& request);
    bool login_locked();
    trading_platform::adapters::HttpResult forward_locked(
        const trading_platform::adapters::HttpRequest& request, GatewayCall call,
        std::string_view client);
    bool pace_locked(GatewayCall call);
    std::string new_handle_locked();
    std::string session_reply_locked(const std::string& handle) const;
    void audit_locked(std::string_view client, GatewayCall call,
                      const trading_platform::adapters::HttpResult& result,
                      std::chrono::milliseconds latency, std::string_view note);

    GatewayConfig config_;
    trading_platform::adapters::HttpTransportPort& upstream_;
    DrillRestCredentials credentials_;
    DrillClock& clock_;
    LogLine log_;
    std::uint64_t handle_seed_;
    std::uint64_t handle_counter_{0};

    mutable std::mutex mutex_;
    std::optional<Credential> token_;
    std::set<std::string> handles_;
    std::optional<std::chrono::steady_clock::time_point> last_login_attempt_;
    std::chrono::steady_clock::time_point next_order_{};
    std::chrono::steady_clock::time_point next_read_{};
    std::optional<trading_platform::adapters::HttpResponse> book_cache_;
    std::chrono::steady_clock::time_point book_cache_at_{};
    GatewayStats stats_;
    std::optional<GatewayRiskIo> risk_io_;
    bool tripped_{false};
    std::uint64_t tripped_utc_ns_{0};  // When this gateway saw the trip (for the still-open alert).
    std::optional<GatewayLimits> limits_;  // In force (margin bands); none before the first check.
    std::optional<GatewayLimits> band_;    // From the last margin read.
    std::optional<std::int64_t> margin_paise_;  // Last margin read.
    std::uint64_t margin_read_ns_{0};           // When it was read.
    std::uint64_t margin_attempt_ns_{0};        // Last attempt (0 = none yet).
    bool margin_failed_{false};                 // The last attempt failed.
    // 2026-10-15 false flatten (10:44:31: one check with open=14 priced=0 valued every leg at the broker's
    // own figure, -25,925 against a real +3,900): checks in a row with an unpriced open leg, and checks in a
    // row past the cap / the lock. A limit acts only on gateway_confirm_checks consecutive breaches.
    std::uint32_t unpriced_checks_{0};
    std::uint32_t cap_breaches_{0};
    std::uint32_t lock_breaches_{0};
    // Flatten state: net per (instrument, product, segment) at the previous check,
    // own tags -> when placed or last cancelled, instruments with an own order working.
    std::map<std::tuple<std::uint64_t, std::string, std::string>, std::int64_t> flatten_prev_net_;
    std::map<std::string, std::uint64_t> flatten_orders_;
    std::set<std::uint64_t> flatten_working_;
    // Last own order per position and the net it was placed against: no new order
    // while the net is unchanged unless the book shows that order cancelled or rejected.
    std::map<std::tuple<std::uint64_t, std::string, std::string>, std::pair<std::string, std::int64_t>>
        flatten_last_;
    std::uint64_t flatten_seq_{0};
    bool flatten_flat_logged_{false};
};

// The account limit from LT_GW_RISK_* keys (all required; dotted paths):
//   LT_GW_RISK_DAY_POSITIONS_PATH, LT_GW_RISK_NET_POSITIONS_PATH (path + query),
//   LT_GW_RISK_PLACE_PATH, LT_GW_RISK_POSITIONS_ARRAY_PATH, LT_GW_RISK_FIELD_INSTRUMENT,
//   _BUY_QTY, _SELL_QTY, _BUY_AVG, _SELL_AVG, _NET_QTY, _REALIZED, _UNREALIZED,
//   LT_GW_RISK_PLACE_INSTRUMENT_FIELD, _PLACE_SIDE_FIELD, _PLACE_QUANTITY_FIELD,
//   LT_GW_RISK_SIDE_BUY_VALUE, LT_GW_RISK_LOSS_CAP (rupees, 1000-500000),
//   LT_GW_RISK_KILL_FILE, LT_GW_RISK_LTP_FILE.
// Optional: LT_GW_RISK_PROFIT_LOCK (rupees, 1000-500000): day MTM >= +lock trips
//   the same kill switch (reason PROFIT_LOCK).
// Optional: LT_GW_RISK_FIELD_BUY_AMOUNT and LT_GW_RISK_FIELD_SELL_AMOUNT (both or
//   neither): exact traded values per row, preferred over qty x average.
// Optional: LT_GW_RISK_BALANCE_PATH, LT_GW_RISK_MARGIN_USED_PATH and
//   LT_GW_RISK_MARGIN_BANDS (all three or none) turn on the margin bands;
//   bands are "from_margin:limit,..." in rupees, both ascending, each limit
//   1000-500000 and not below the configured cap and lock. Optional with them:
//   LT_GW_RISK_BAND_DROP_BUFFER (rupees, 500-50000, default 2000) and
//   LT_GW_RISK_MARGIN_READ_S (seconds between balance reads, 5-600, default 30).
// Optional: LT_GW_FLATTEN=ON, then all required: the LT_STRATEGY_* order
//   vocabulary, LT_GW_FLATTEN_CANCEL_PATH, LT_GW_RISK_FIELD_PRODUCT,
//   LT_GW_RISK_FIELD_SEGMENT, LT_GW_FLATTEN_PRODUCT, LT_GW_FLATTEN_SEGMENT (both
//   must be values of LT_STRATEGY_PLACE_STATIC_STRINGS),
//   LT_GW_FLATTEN_BOOK_INSTRUMENT_FIELD, LT_GW_FLATTEN_GRACE_S (5-300),
//   LT_GW_FLATTEN_REPRICE_S (5-120), LT_GW_FLATTEN_MAX_QTY (1-100000),
//   LT_GW_FLATTEN_BUFFER_PCT (1-50), LT_GW_FLATTEN_BUFFER_MIN (rupees, 0.05-100).
std::variant<GatewayRiskConfig, ConfigError> load_gateway_risk_config(const ConfigSource& source,
                                                                      std::string_view base) noexcept;

// Reads the LT_GW_* keys (optional; defaults above) and the session
// vocabulary; `base`, `session_path`, `book_path` come from flags.
std::variant<GatewayConfig, ConfigError> load_gateway_config(const ConfigSource& source,
                                                             std::string_view base,
                                                             std::string_view session_path,
                                                             std::string_view book_path) noexcept;

// ---------------------------------------------------------------------------
// Named pipe (Windows; src/xts_gateway_pipe.cpp)
// ---------------------------------------------------------------------------

// Client end: connects to `name` (waits up to `connect_timeout` for a free
// instance); each read waits at most `read_timeout`. nullptr when the pipe is
// not there.
std::unique_ptr<FrameChannel> open_gateway_pipe(std::wstring_view name,
                                                std::chrono::milliseconds connect_timeout,
                                                std::chrono::milliseconds read_timeout) noexcept;

// Server end: serves clients until `stop` returns true (checked between
// connections and every poll). One thread per client. Access: the current
// user and SYSTEM only; remote clients rejected. false: the pipe could not be
// created (for example another gateway already serves it).
bool serve_gateway_pipe(std::wstring_view name,
                        const std::function<std::string(std::string_view payload)>& on_request,
                        const std::function<bool()>& stop) noexcept;

// ---------------------------------------------------------------------------
// Gateway mode for strategy and dashboard binaries
// ---------------------------------------------------------------------------

// LT_TRANSPORT=gateway in the process environment (set by the launcher when
// the gateway's pipe is up). LT_GATEWAY_PIPE overrides the pipe name.
inline constexpr std::string_view env_transport = "LT_TRANSPORT";
inline constexpr std::string_view env_gateway_pipe = "LT_GATEWAY_PIPE";
inline constexpr std::chrono::milliseconds gateway_client_connect_timeout{3000};
// Covers the gateway's pacing queue limit plus one broker call.
inline constexpr std::chrono::milliseconds gateway_client_read_timeout{15000};

[[nodiscard]] bool gateway_mode_requested() noexcept;

// A binary that logs in to XTS by itself (direct mode) holds this marker (a
// named mutex in the user's session) for as long as it runs. The gateway
// refuses to start while one exists: its login would end that session.
// Gateway clients never hold it. Released when the process ends.
void mark_direct_xts_session() noexcept;
[[nodiscard]] bool direct_xts_session_marked() noexcept;

// Placeholder credentials: in gateway mode the binary's session POST is
// answered by the gateway and its body is never sent.
std::optional<DrillRestCredentials> gateway_placeholder_credentials() noexcept;

// A GatewayClientTransport over the gateway's pipe.
std::unique_ptr<trading_platform::adapters::HttpTransportPort> make_gateway_client_transport() noexcept;

}  // namespace live_transport
