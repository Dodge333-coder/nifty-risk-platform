#pragma once

// ATM iron condor / iron fly (LIVE-TR-009; core TPLAT-089).
//
// The logic behind the live_iron_condor binary, kept in the harness library
// so that the offline tests can drive every part of it without a socket. The
// binary (tools/live_iron_condor.cpp) only wires the WinHTTP REST transport,
// the process environment, the local files, the clocks, and the standard
// streams into run_condor_cli().
//
// Design (parameter values below are illustrative defaults):
//   1. Size: --lots (default condor_lots) lots of condor_lot_size on every leg.
//   2. Strikes: ATM = spot rounded half up to 50 points; short CE and short PE
//      at the ATM strike; hedge CE at ATM + hedge distance, hedge PE at ATM -
//      hedge distance (default 1000 points), unless --hedge-ce-strike /
//      --hedge-pe-strike name the strikes (a launcher may pick them by
//      price). The expiry is the earliest one on or after the run date that
//      both masters list. The product type (NRML) is a launcher static field,
//      not code.
//   3. Quotes: last traded prices from the market-data recorder's snapshot
//      file; no bid or ask. A hedge outside the recorder's window has no
//      price: its entry is a BUY limit at the hedge price cap, its exit a SELL
//      limit at the floor price (both marketable).
//   4. Entry (RMS order): BUY both hedges, confirm both filled; then SELL both
//      shorts, confirm both filled. Hedge BUY limit min(LTP + 0.50, cap);
//      short SELL limit max(LTP - 1.00, one tick). A leg not fully filled in
//      condor_fill_window is cancelled and everything filled is unwound
//      (shorts bought back first, then hedges sold); the run ends in
//      MANUAL_ACTION_REQUIRED. LIVE-TR-017: a short's unfilled remainder is
//      first re-placed at a fresh limit up to --short-reprice-tries times
//      while within --short-max-slip of the first limit.
//   5. Stop: per side, stop = fill price x condor_stop_mult_x10 / 10 (half up
//      to the paisa). When
//      the short's LTP is at or above its stop, that side only is squared off
//      (short bought back, then its hedge sold); the other side stays open.
//      No combined loss cap.
//   6. Buy-back chase: first limit min(LTP + 3.00, fill x condor_chase_cap_mult_x10
//      / 10); unfilled after
//      condor_chase_window it is cancelled and re-placed at LTP + 5.00, up to
//      condor_max_buyback_attempts. Hedge sale: max(LTP - 0.30, 0.05), then
//      0.05. Never a sentinel price.
//   7. Time exit: every open side is squared off at the exit time (default
//      15:00 local). A live entry is refused before 09:15 or from the exit
//      time on.
//   8. A snapshot older than the stale limit for longer than the stale limit
//      squares off every open side (fail closed).
//   9. Any uncertain order (unknown placement outcome, ambiguous book entry,
//      cancel not confirmed, more filled than ordered) stops the run at once
//      with MANUAL_ACTION_REQUIRED: the operator takes over from the dealer
//      terminal. The state file says which legs may be open. LIVE-TR-017: an
//      unknown placement outcome is first resolved by the order's tag in the
//      order book (see key_uncertain_resolve_ms).
//  10. The active state is written to the state file (temporary file, then
//      replace) after every change. A state file whose phase is not FLAT
//      refuses a new start.
//
// Every host, path, field name, header name, status value, and protocol value
// is injected at run time (ADR-0005 H8). Output holds step names, leg roles,
// strikes, prices in paise, quantities, HTTP status codes, and error names; no
// credential, token, auth id, order id, order tag, or instrument id is
// printed.
//
// Nothing here throws.

#include <live_transport/atm_selection.hpp>
#include <live_transport/canary_drill.hpp>
#include <live_transport/credential.hpp>
#include <live_transport/handshake_drill.hpp>
#include <live_transport/instrument_mapper.hpp>
#include <live_transport/strategy_drill.hpp>
#include <live_transport/transport_config.hpp>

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
#include <variant>
#include <vector>

namespace live_transport {

// ---------------------------------------------------------------------------
// Envelope
// ---------------------------------------------------------------------------

// Illustrative default; production values are supplied at run time and are not published.
inline constexpr std::uint64_t condor_lot_size = 65;
inline constexpr std::uint64_t condor_lots = 2;  // Default lots per leg.
inline constexpr std::uint64_t condor_quantity = condor_lot_size * condor_lots;  // 130
inline constexpr std::uint64_t condor_min_lots = 1;  // --lots envelope
inline constexpr std::uint64_t condor_max_lots = 5;
inline constexpr std::uint64_t condor_stop_mult_x10 = 20;       // Per-side stop: fill x 2.0
inline constexpr std::uint64_t condor_chase_cap_mult_x10 = 22;  // First buy-back cap: fill x 2.2
inline constexpr std::uint64_t condor_strike_step_paise = 5000;                    // 50 points
inline constexpr std::uint64_t condor_default_hedge_distance_paise = 100000;       // 1000 points
inline constexpr std::uint64_t condor_min_hedge_distance_paise = 10000;            // 100 points
inline constexpr std::uint64_t condor_max_hedge_distance_paise = 300000;           // 3000 points
inline constexpr std::uint64_t condor_default_hedge_cap_paise = 300;               // Rs 3.00
inline constexpr std::uint64_t condor_max_hedge_cap_paise = 2000;                  // Rs 20.00
inline constexpr std::uint64_t condor_hedge_entry_add_paise = 50;                  // + Rs 0.50
inline constexpr std::uint64_t condor_short_entry_sub_paise = 100;                 // - Rs 1.00
inline constexpr std::uint64_t condor_first_chase_add_paise = 300;                 // + Rs 3.00
inline constexpr std::uint64_t condor_next_chase_add_paise = 500;                  // + Rs 5.00
inline constexpr std::uint64_t condor_hedge_exit_sub_paise = 30;                   // - Rs 0.30
inline constexpr std::uint64_t condor_floor_price_paise = 5;                       // Rs 0.05
inline constexpr std::uint64_t condor_max_price_paise = 9999999;
inline constexpr std::uint32_t condor_entry_open_minute = 9 * 60 + 15;  // No entry before.
inline constexpr std::uint32_t condor_default_exit_minute = 15 * 60 + 0;
inline constexpr std::uint32_t condor_min_exit_minute = 9 * 60 + 20;
inline constexpr std::uint32_t condor_max_exit_minute = 15 * 60 + 25;
inline constexpr std::uint32_t condor_default_stale_limit_s = 60;
inline constexpr std::uint32_t condor_min_stale_limit_s = 5;
inline constexpr std::uint32_t condor_max_stale_limit_s = 600;
inline constexpr std::chrono::milliseconds condor_fill_window{5000};
inline constexpr std::chrono::milliseconds condor_chase_window{3000};
inline constexpr std::uint32_t condor_max_buyback_attempts = 6;
inline constexpr std::uint32_t condor_max_hedge_exit_attempts = 3;
inline constexpr std::uint32_t condor_file_read_attempts = 5;
inline constexpr std::chrono::milliseconds condor_file_retry_pause{100};

// LIVE-TR-017 (2026-10-13): slow broker API.
// An order whose placement outcome is unknown (transport timeout, 5xx, no
// order id) is looked up in the order book by its tag for up to the resolve
// window (LT_STRATEGY_UNCERTAIN_RESOLVE_MS, 5000..60000, default 20000). Seen
// -> placed; still absent after the window on at least
// condor_uncertain_min_good_reads good book reads -> not placed (nothing
// filled); otherwise it stays uncertain (MANUAL_ACTION_REQUIRED).
inline constexpr std::string_view key_uncertain_resolve_ms = "LT_STRATEGY_UNCERTAIN_RESOLVE_MS";
inline constexpr std::chrono::milliseconds condor_default_uncertain_resolve{20000};
inline constexpr std::uint64_t condor_min_uncertain_resolve_ms = 5000;
inline constexpr std::uint64_t condor_max_uncertain_resolve_ms = 60000;
inline constexpr std::uint32_t condor_uncertain_min_good_reads = 3;
// A failed book read never ends a window: when the read at a window's end
// failed, it is read again up to this many times before the decision.
inline constexpr std::uint32_t condor_book_deadline_retries = 2;
// A short SELL entry not fully filled in the fill window is cancelled and its
// remainder re-placed at a fresh limit (same formula) up to
// --short-reprice-tries times, while the new limit + --short-max-slip is at or
// above the first limit; only then the entry is unwound as before.
inline constexpr std::uint32_t condor_default_short_reprice_tries = 3;
inline constexpr std::uint32_t condor_max_short_reprice_tries = 5;
inline constexpr std::uint64_t condor_default_short_max_slip_paise = 300;  // Rs 3.00
inline constexpr std::uint64_t condor_max_short_max_slip_paise = 2000;     // Rs 20.00

// ---------------------------------------------------------------------------
// Pure pricing (integer paise)
// ---------------------------------------------------------------------------

// Spot rounded half up to the nearest 50-point strike; nullopt for 0.
std::optional<std::uint64_t> condor_atm_strike_paise(std::uint64_t spot_paise) noexcept;

// fill x condor_stop_mult_x10 / 10, half up to the paisa.
std::uint64_t condor_stop_paise(std::uint64_t fill_paise) noexcept;

// Rounds to a multiple of `tick` (tick > 0); down never goes below one tick.
std::uint64_t condor_round_up(std::uint64_t paise, std::uint64_t tick) noexcept;
std::uint64_t condor_round_down(std::uint64_t paise, std::uint64_t tick) noexcept;

// Hedge BUY: min(LTP + 0.50, cap), or the cap when there is no LTP; up to tick.
std::uint64_t condor_hedge_entry_limit(std::optional<std::uint64_t> ltp_paise,
                                       std::uint64_t cap_paise, std::uint64_t tick) noexcept;

// Short SELL: max(LTP - 1.00, one tick); down to tick.
std::uint64_t condor_short_entry_limit(std::uint64_t ltp_paise, std::uint64_t tick) noexcept;

// A re-priced short SELL limit is allowed while new + max_slip >= first.
bool condor_reprice_allowed(std::uint64_t first_limit_paise, std::uint64_t new_limit_paise,
                            std::uint64_t max_slip_paise) noexcept;

// LT_STRATEGY_UNCERTAIN_RESOLVE_MS: unset -> the default; digits within
// 5000..60000 -> that many ms; anything else -> nullopt (INVALID_VALUE).
std::optional<std::chrono::milliseconds>
load_uncertain_resolve(const ConfigSource& source) noexcept;

// Short buy-back: attempt 0 min(LTP + 3.00, fill x condor_chase_cap_mult_x10 / 10); later LTP + 5.00; up
// to tick.
std::uint64_t condor_buyback_limit(std::uint64_t ltp_paise, std::uint64_t fill_paise,
                                   std::uint32_t attempt, std::uint64_t tick) noexcept;

// Hedge SELL: attempt 0 max(LTP - 0.30, 0.05) (0.05 without an LTP); later
// 0.05; down to tick, at least one tick.
std::uint64_t condor_hedge_exit_limit(std::optional<std::uint64_t> ltp_paise,
                                      std::uint32_t attempt, std::uint64_t tick) noexcept;

// A non-negative decimal amount of rupees ("726.05", "0.05", "22776.099609375",
// "125") rounded half up to the paisa. No sign, exponent, or space; at most 9
// integer and 15 fraction digits.
std::optional<std::uint64_t> parse_rupees_paise(std::string_view text) noexcept;

// "HH:MM" to minutes after midnight.
std::optional<std::uint32_t> parse_clock_minute(std::string_view text) noexcept;

// ---------------------------------------------------------------------------
// Snapshot file
// ---------------------------------------------------------------------------

struct LtpSnapshot {
    std::uint64_t written_utc_ns{0};
    // Security id -> LTP in paise. An id listed twice is dropped.
    std::map<std::uint64_t, std::uint64_t> ltp_paise;
};

// {"written_utc_ns":<n>,"instruments":[{"security_id":<n>,"ltp":<rupees>,...},...]}.
// Entries without a usable id or a positive LTP are skipped.
std::optional<LtpSnapshot> parse_ltp_snapshot(std::string_view text) noexcept;

// ---------------------------------------------------------------------------
// Legs and state
// ---------------------------------------------------------------------------

// Numeric values may be reported; never change or reuse them.
enum class CondorLegRole : std::uint8_t {
    HEDGE_CE = 0,
    HEDGE_PE = 1,
    SHORT_CE = 2,
    SHORT_PE = 3,
};

inline constexpr std::size_t condor_leg_count = 4;

std::string_view to_string(CondorLegRole v) noexcept;

struct CondorLeg {
    CondorLegRole role{CondorLegRole::HEDGE_CE};
    MappedInstrument instrument;
    std::uint64_t open_qty{0};
    std::uint64_t entry_paise{0};  // Average fill (shorts: the stop's basis).
    std::uint64_t stop_paise{0};   // Shorts only.
};

enum class CondorPhase : std::uint8_t {
    FLAT = 0,
    ENTERING = 1,
    OPEN = 2,
    EXITING = 3,
    MANUAL = 4,  // A position or order may remain; the operator takes over.
};

std::string_view to_string(CondorPhase v) noexcept;

// The state file's content (JSON).
std::string render_condor_state(CondorPhase phase, std::span<const CondorLeg> legs,
                                std::uint64_t updated_utc_ns);

// The phase recorded in a state file; nullopt when it cannot be read.
std::optional<std::string> read_condor_state_phase(std::string_view text) noexcept;

// ---------------------------------------------------------------------------
// Command line
// ---------------------------------------------------------------------------

inline constexpr std::string_view flag_execute_condor = "--execute-condor";
inline constexpr std::string_view flag_dry_run = "--dry-run";
inline constexpr std::string_view flag_ltp_file = "--ltp-file";
inline constexpr std::string_view flag_state_file = "--state-file";
inline constexpr std::string_view flag_hedge_distance = "--hedge-distance";    // Points
inline constexpr std::string_view flag_hedge_max_price = "--hedge-max-price";  // Rupees
// Absolute hedge strikes (points); each overrides --hedge-distance for its side.
// CE must be above ATM, PE below, within the distance envelope.
inline constexpr std::string_view flag_hedge_ce_strike = "--hedge-ce-strike";
inline constexpr std::string_view flag_hedge_pe_strike = "--hedge-pe-strike";
inline constexpr std::string_view flag_exit_time = "--exit-time";              // HH:MM
inline constexpr std::string_view flag_stale_limit_s = "--stale-limit-s";      // Seconds
inline constexpr std::string_view flag_condor_lots = "--lots";  // Lots per leg, 1..5 (default 2)
// LIVE-TR-017: re-prices of an unfilled short entry (0..5, default 3; 0 = the
// old immediate unwind) and the most the re-priced limit may fall below the
// first one (rupees, 0..20.00, default 3.00). Shared by every strategy binary.
inline constexpr std::string_view flag_short_reprice_tries = "--short-reprice-tries";
inline constexpr std::string_view flag_short_max_slip = "--short-max-slip";
// --auth-id, --rest-base-uri, --session-path, --orders-path (handshake drill),
// --place-path, --cancel-path, --tick-size (canary drill), --dhan-master,
// --xts-master, --spot-file (strategy drill) are shared.

struct CondorOptions {
    bool execute{false};
    bool dry_run{false};
    std::optional<std::string> auth_id;
    std::optional<std::string> rest_base_uri;
    std::optional<std::string> session_path;
    std::optional<std::string> orders_path;
    std::optional<std::string> place_path;
    std::optional<std::string> cancel_path;
    std::optional<std::uint64_t> tick_paise;
    std::optional<std::string> dhan_master;
    std::optional<std::string> xts_master;
    std::optional<std::string> spot_file;
    std::optional<std::string> ltp_file;
    std::optional<std::string> state_file;
    std::uint64_t hedge_distance_paise{condor_default_hedge_distance_paise};
    std::uint64_t hedge_cap_paise{condor_default_hedge_cap_paise};
    std::optional<std::uint64_t> hedge_ce_strike_paise;
    std::optional<std::uint64_t> hedge_pe_strike_paise;
    std::uint32_t exit_minute{condor_default_exit_minute};
    std::uint32_t stale_limit_s{condor_default_stale_limit_s};
    std::uint64_t lots{condor_lots};
    std::uint32_t short_reprice_tries{condor_default_short_reprice_tries};
    std::uint64_t short_max_slip_paise{condor_default_short_max_slip_paise};
    MapConfigSource config;  // --LT_KEY=value; over the environment.
};

// Every file flag and --tick-size are required; a live run (no --dry-run)
// also needs every REST flag. Values outside the envelope are INVALID_VALUE.
std::variant<CondorOptions, DrillArgFailure>
parse_condor_arguments(std::span<const std::string_view> args) noexcept;

// A live run needs --execute-condor and a valid --auth-id; a dry run needs
// neither.
std::optional<DrillGuardRefusal> check_condor_guard(const CondorOptions& options) noexcept;

// Account kill switch (2026-10-07): a file whose "date" member is today's
// run date means "square off and do not enter" (written by the session
// gateway at the combined loss cap, or by the manual kill). Optional.
inline constexpr std::string_view key_kill_switch_file = "LT_KILL_SWITCH_FILE";
// This run's own kill file (LIVE-TR-017 trending_fly; LIVE-TR-018 iron_condor and vol_capture):
// holding today's date it squares off every open leg of this run only (the P&L page Exit button).
inline constexpr std::string_view key_run_kill_file = "LT_RUN_KILL_FILE";
// "ALERT": a feed stale past --stale-limit-s is logged once (event=FEED_STALE
// action=ALERT_ONLY) and the run keeps holding; the operator closes by hand
// "EXIT" or unset: square off (the original rule).
inline constexpr std::string_view key_stale_action = "LT_STALE_ACTION";
// A second LTP snapshot in the same schema (XTS market data), read only while
// the primary --ltp-file is stale, with the same freshness limit.
inline constexpr std::string_view key_ltp_backup_file = "LT_LTP_BACKUP_FILE";

// The order book's average traded price member (rupees; number or string).
inline constexpr std::string_view key_condor_book_price_field = "LT_CONDOR_BOOK_PRICE_FIELD";

// ---------------------------------------------------------------------------
// Run
// ---------------------------------------------------------------------------

enum class CondorOutcome : std::uint8_t {
    PASS = 0,                    // Entered and squared off; flat.
    FAIL = 1,                    // Nothing filled; nothing working.
    MANUAL_ACTION_REQUIRED = 2,  // A position or a working order may remain.
};

std::string_view to_string(CondorOutcome v) noexcept;

inline constexpr int condor_exit_pass = 0;
inline constexpr int condor_exit_failed = 1;
inline constexpr int condor_exit_refused = 2;
inline constexpr int condor_exit_setup_failed = 3;
inline constexpr int condor_exit_manual_action = 4;

class CondorEnvironment {
  public:
    virtual ~CondorEnvironment() = default;
    [[nodiscard]] virtual const ConfigSource& configuration() noexcept = 0;
    virtual std::variant<DrillRestCredentials, DrillCredentialFailure>
    take_rest_credentials() noexcept = 0;
    virtual std::variant<std::unique_ptr<trading_platform::adapters::HttpTransportPort>,
                         StartupError>
    make_rest_transport(const RestConfig& config) noexcept = 0;
    // The whole file, at most max_master_bytes.
    virtual std::variant<std::string, MasterFileError> read_file(std::string_view path) noexcept = 0;
    // Writes `path`.tmp, then replaces `path` with it.
    virtual bool write_file_atomic(std::string_view path, std::string_view content) noexcept = 0;
    [[nodiscard]] virtual std::optional<std::string> run_date() noexcept = 0;  // YYYY-MM-DD
    [[nodiscard]] virtual std::optional<std::uint32_t> local_minute() noexcept = 0;
    [[nodiscard]] virtual std::uint64_t utc_now_ns() noexcept = 0;
    virtual DrillClock& clock() noexcept = 0;
    [[nodiscard]] virtual std::uint64_t order_tag_seed() noexcept = 0;
    virtual void out(std::string_view line) noexcept = 0;
    virtual void err(std::string_view line) noexcept = 0;
    // True once the operator asked this run to square off (x key in its
    // console). Never blocks. Default: never.
    [[nodiscard]] virtual bool operator_exit_requested() noexcept { return false; }

  protected:
    CondorEnvironment() = default;
    CondorEnvironment(const CondorEnvironment&) = default;
    CondorEnvironment& operator=(const CondorEnvironment&) = default;
};

struct CondorPlan {
    // The strategy drill's plan carries the targets and the vocabularies; its
    // instrument is set per order.
    StrategyPlan orders;
    std::string price_field;
    std::array<CondorLeg, condor_leg_count> legs;
    std::uint64_t tick_paise{0};
    std::uint64_t hedge_cap_paise{0};
    std::uint32_t exit_minute{0};
    std::uint32_t stale_limit_s{0};
    std::uint64_t quantity{condor_quantity};  // Every leg: lots x condor_lot_size.
    std::string ltp_file;
    std::string state_file;
    std::uint64_t tag_seed{0};
    std::string kill_file;  // Empty: no kill switch.
    std::string run_kill_file;  // LT_RUN_KILL_FILE (LIVE-TR-018); empty: none.
    bool stale_alert_only{false};  // LT_STALE_ACTION=ALERT: a stale feed never squares off.
    std::string ltp_backup_file;   // LT_LTP_BACKUP_FILE; empty: no backup feed.
    // LIVE-TR-017.
    std::chrono::milliseconds uncertain_resolve{condor_default_uncertain_resolve};
    std::uint32_t short_reprice_tries{condor_default_short_reprice_tries};
    std::uint64_t short_max_slip_paise{condor_default_short_max_slip_paise};
};

class IronCondor {
  public:
    // Logs in, enters, holds, and exits. Never throws.
    static CondorOutcome run(const CondorPlan& plan,
                             trading_platform::adapters::HttpTransportPort& rest,
                             const DrillRestCredentials& credentials,
                             CondorEnvironment& environment) noexcept;
};

// ATM for every strategy: among the
// spot-rounded ATM and atm_candidate_strikes_each_side strikes either side,
// the strike whose CE and PE last prices in `snapshot` are closest (the
// synthetic-future strike); the spot-rounded ATM when none is fully quoted.
AtmChoice choose_condor_atm(const InstrumentMapper& mapper, const std::string& underlying,
                            const std::string& expiry, std::uint64_t spot_atm_paise,
                            const LtpSnapshot& snapshot) noexcept;

// True when `kill_file` holds today's run date (see key_kill_switch_file).
bool kill_switch_active(CondorEnvironment& environment, std::string_view kill_file) noexcept;
// 1..max_master_path_size printable characters (the rule for every file flag).
bool is_valid_condor_file_path(std::string_view path) noexcept;

std::string_view condor_usage() noexcept;

// Parse, guard, configuration, masters, files, (dry run: print the plan and
// stop), credentials, transport, run. Returns one of the condor_exit_* codes.
int run_condor_cli(std::span<const std::string_view> args, CondorEnvironment& environment) noexcept;

}  // namespace live_transport
