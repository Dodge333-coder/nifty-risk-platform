#pragma once

// Trending iron fly: Strategy 2 (DOWN) and Strategy 3 (UP) (core TPLAT-089).
//
// Same dynamics as the iron fly (iron_condor.hpp, LIVE-TR-009), with
// unequal sides and a profit target. Built only into live_trending_fly and its
// test (not the harness library), so Strategy 1's binary is never relinked by
// this code. It reuses the library's pricing, snapshot, state-file, and
// argument functions unchanged.
//
//   Mode  | CE side (short ATM CE + hedge CE) | PE side (short ATM PE + hedge PE)
//   DOWN  | trend_heavy_lots                  | trend_light_lots
//   UP    | trend_light_lots                  | trend_heavy_lots
//   (illustrative defaults: 2 lots (130) heavy, 1 lot (65) light)
//
// 1. Strikes: shorts at ATM (spot rounded half up to 50); hedges at the
//    strikes the launcher passes (--hedge-ce-strike / --hedge-pe-strike), else
//    ATM +- hedge distance.
// 2. Entry (RMS order): BUY both hedges, confirm both filled; then SELL both
//    shorts, confirm both filled. Any leg not fully filled: cancel, unwind
//    everything filled (shorts first), MANUAL_ACTION_REQUIRED.
// 3. Stop: per side, fill x the side stop multiple; that side only is squared off (short bought
//    back, then its hedge sold).
// 4. Chase: buy-back min(LTP + 3.00, fill x 2.2), then LTP + 5.00 every 3 s,
//    up to 6; hedge sale max(LTP - 0.30, 0.05), then 0.05, up to 3. Never a
//    sentinel price.
// 5. Profit target (default Rs 4,000): realised P&L of closed legs plus the
//    open legs marked at their LTP reaches the target -> every open side is
//    squared off. A hedge without an LTP is marked at 0 (it can only make the
//    target later, never sooner). Brokerage and taxes are not deducted.
// 6. Time exit 15:00; no entry before 09:15 or from the exit time on; a
//    snapshot stale for longer than the limit squares off every side.
// 7. Any uncertain order stops the run at once: MANUAL_ACTION_REQUIRED.
//    LIVE-TR-017: an unknown placement outcome is first resolved by the
//    order's tag in the book (iron_condor.hpp, key_uncertain_resolve_ms), and
//    a short's unfilled remainder is re-priced (--short-reprice-tries,
//    --short-max-slip) before the entry is unwound.
// 8. State file written after every change; a state file not FLAT refuses a
//    new start.
// 9. LIVE-TR-017 (orchestrator): --LT_RUN_KILL_FILE=<path> is a second kill
//    file for this run only (same {"date":"YYYY-MM-DD",...} format; checked at
//    startup and while holding, event=RUN_KILL); --profit-target=0 means no
//    target; --side-stop-mult=<0 | 1.1..5.0> (default 2.0; 0 = no per-side
//    stop); --atm-strike=<points> overrides the short ATM strike (within 100
//    points of the engine's own choice, on the 50-point grid, in both masters).
//
// Nothing here throws.

#include <live_transport/iron_condor.hpp>

#include <array>
#include <chrono>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>

namespace live_transport {

enum class TrendMode : std::uint8_t {
    DOWN = 0,  // Strategy 2: CE side heavy.
    UP = 1,    // Strategy 3: PE side heavy.
};

std::string_view to_string(TrendMode v) noexcept;

// Illustrative default; production values are supplied at run time and are not published.
inline constexpr std::uint64_t trend_heavy_lots = 2;
inline constexpr std::uint64_t trend_light_lots = 1;
inline constexpr std::uint64_t trend_default_profit_target_paise = 400000;  // Rs 4,000
inline constexpr std::uint64_t trend_max_profit_target_paise = 10000000;    // Rs 1,00,000
inline constexpr std::chrono::seconds trend_pnl_log_interval{60};

inline constexpr std::string_view flag_execute_trend = "--execute-trend";
inline constexpr std::string_view flag_mode = "--mode";                    // DOWN | UP
inline constexpr std::string_view flag_profit_target = "--profit-target";  // Rupees
// Strategy 11: explicit lots per side (both or neither; each
// 1..trend_max_side_lots; they replace the --mode sizes) and both shorts moved
// by n strikes from ATM (-3..+3; +1 = both shorts at ATM + 50).
inline constexpr std::string_view flag_ce_lots = "--ce-lots";
inline constexpr std::string_view flag_pe_lots = "--pe-lots";
inline constexpr std::string_view flag_short_shift = "--short-shift-steps";
// Envelope for --ce-lots / --pe-lots; the parser takes one digit.
inline constexpr std::uint64_t trend_max_side_lots = 9;
inline constexpr std::int64_t trend_max_short_shift = 3;
// Strategy 17: strangle shorts. --strangle-steps=n (0..3, default
// 0) moves the CE short n strikes up and the PE short n strikes down from ATM
// (after --short-shift-steps); n = 1: SELL CE ATM + 50 and PE ATM - 50.
inline constexpr std::string_view flag_strangle_steps = "--strangle-steps";
inline constexpr std::int64_t trend_max_strangle_steps = 3;
// LIVE-TR-017 (automated orchestrator). key_run_kill_file: iron_condor.hpp (LIVE-TR-018).
inline constexpr std::string_view flag_side_stop_mult = "--side-stop-mult";  // 0 | 1.1..5.0
// Illustrative default; production values are supplied at run time and are not published.
inline constexpr std::uint64_t trend_default_side_stop_mult = 200;  // x100: 2.00
inline constexpr std::uint64_t trend_min_side_stop_mult = 110;
inline constexpr std::uint64_t trend_max_side_stop_mult = 500;
inline constexpr std::string_view flag_atm_strike = "--atm-strike";  // Points
inline constexpr std::uint64_t trend_max_atm_override_paise = 10000;  // 100 points
// Strategy 28: 0 = nearest expiry (default, unchanged), 1 = the next listed expiry
// (InstrumentMapper::ranked_expiry, LIVE-TR-023). Both sides use the same expiry.
inline constexpr std::string_view flag_trend_expiry_rank = "--expiry-rank";
inline constexpr std::uint64_t trend_max_expiry_rank = 1;
// Strategy 29: --pe-shift-steps=n (-3..+3, default 0)
// moves ONLY the PE short n strikes (after --short-shift-steps and --strangle-steps); +1 = PE short at ATM + 50.
inline constexpr std::string_view flag_pe_shift = "--pe-shift-steps";
inline constexpr std::int64_t trend_max_pe_shift = 3;
// Carry-over (LIVE-TR-025): --adopt-state=<file> takes back a run that was released overnight
// (an operator script stops the engine with no order and keeps its state file as *.released-HHmmss.json). The file
// must be a condor_active_state/1 record in phase OPEN with the four legs. Its legs (expiry, strike, type) replace the
// strike selection: each must resolve in both masters to the ids in the file, on the nearest/ranked expiry, with the
// open quantity of --ce-lots/--pe-lots. No entry order is sent: the run starts holding the file's open quantities at the
// file's entry prices, and exits like any run (time exit, run kill, kill switch, operator exit).
inline constexpr std::string_view flag_adopt_state = "--adopt-state";

// Quantity per leg, indexed by CondorLegRole.
std::array<std::uint64_t, condor_leg_count> trend_leg_quantities(TrendMode mode) noexcept;

// Mark-to-market P&L in paise: `realised` plus every open leg at its LTP
// (shorts: entry - LTP; hedges: LTP - entry, an unquoted hedge at 0). nullopt
// while an open short has no LTP.
std::optional<std::int64_t>
trend_mark_to_market(std::span<const CondorLeg> legs,
                     std::span<const std::optional<std::uint64_t>> ltps,
                     std::int64_t realised) noexcept;

// Per-side stop: fill x mult / 100, half up to the paisa (mult 200 = fill
// x 2.0, the iron fly's condor_stop_paise); 0 when mult is 0 (no per-side stop).
std::uint64_t trend_stop_paise(std::uint64_t fill_paise, std::uint64_t mult_x100) noexcept;

struct TrendOptions {
    CondorOptions base;  // Every Strategy 1 flag except --execute-condor.
    std::optional<TrendMode> mode;
    std::uint64_t profit_target_paise{trend_default_profit_target_paise};
    std::optional<std::uint64_t> ce_lots;
    std::optional<std::uint64_t> pe_lots;
    std::int64_t short_shift_steps{0};
    std::int64_t strangle_steps{0};
    std::uint64_t side_stop_mult{trend_default_side_stop_mult};  // x100; 0 = no stop.
    std::optional<std::uint64_t> atm_strike_paise;               // --atm-strike.
    std::uint64_t expiry_rank{0};                                // --expiry-rank: 0 nearest, 1 next.
    std::int64_t pe_shift_steps{0};                              // --pe-shift-steps: PE short only.
    std::optional<std::string> adopt_state;                      // --adopt-state: released run to take back.
};

// --mode is required. --execute-trend arms a live run (--execute-condor is
// refused here). The other flags are parsed and checked as in
// parse_condor_arguments().
std::variant<TrendOptions, DrillArgFailure>
parse_trend_arguments(std::span<const std::string_view> args) noexcept;

std::string_view trend_usage() noexcept;

// Parse, guard, files, plan (dry run: print and stop), credentials, run.
// Returns one of the condor_exit_* codes.
int run_trend_cli(std::span<const std::string_view> args, CondorEnvironment& environment) noexcept;

}  // namespace live_transport
