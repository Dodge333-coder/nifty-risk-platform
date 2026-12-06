#pragma once

// Single-sided volatility capture: Strategy 4 (--side=CALL) and Strategy 5
// (--side=PUT) (core TPLAT-089).
//
// Built only into live_vol_capture and its test (not the harness library), so
// no other strategy binary is relinked by it. Reuses the library's pricing,
// snapshot, state-file, and argument functions unchanged.
//
// 1. Size: --lots (default 1) x 65 on both legs (65).
// 2. Strikes: ATM = spot rounded half up to 50. Short at OTM+1: CALL ATM + 50,
//    PUT ATM - 50 (--otm-steps=n: 50n; n = 0 sells the ATM strike, Strategies
//    18/19, LIVE-TR-016). Hedge at the strike the launcher passes
//    (--hedge-ce-strike / --hedge-pe-strike), else ATM +- hedge distance
//    (default 1000).
//    The hedge must be at least 100 points beyond the short.
// 3. Entry (RMS order): BUY the hedge, confirm fully filled within 5 s; only
//    then SELL the short, confirm within 5 s. Hedge not filled: cancel and
//    stop (anything filled is sold back). Short not filled: cancel, buy back
//    what filled, sell the hedge. Both end MANUAL_ACTION_REQUIRED unless
//    nothing filled.
// 4. Stop: short fill + --sl-points (default 20.00 rupees of premium), or with
//    --sl-percent=p short fill + p% of the fill, rounded up to a tick
//    (p = 50: stop at 1.5x the fill). LTP at or above the stop: short bought
//    back, then the hedge sold.
// 5. Chase: buy-back min(LTP + 3.00, fill + sl + 5.00), then LTP + 5.00 every
//    3 s, up to 6; hedge sale max(LTP - 0.30, 0.05), then 0.05, up to 3. Never
//    a sentinel price.
// 6. Exit at 15:00, on a stale snapshot, or when the operator presses x.
// 7. Product type: --product-type (only NRML) must appear as
//    productType:<value> in LT_STRATEGY_PLACE_STATIC_STRINGS, else refused.
// 8. Any uncertain order stops the run at once: MANUAL_ACTION_REQUIRED. The
//    state file is written after every change; not FLAT refuses a new start.
// 9. LIVE-TR-017: an unknown placement outcome is first resolved by the
//    order's tag in the book (iron_condor.hpp, key_uncertain_resolve_ms); a
//    short not fully filled is re-priced (--short-reprice-tries, default 3;
//    --short-max-slip, default 3.00) before the hedge is sold back.
//
// Nothing here throws.

#include <live_transport/iron_condor.hpp>

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>

namespace live_transport {

enum class CaptureSide : std::uint8_t {
    CALL = 0,  // Strategy 4.
    PUT = 1,   // Strategy 5.
};

std::string_view to_string(CaptureSide v) noexcept;

// Illustrative default; production values are supplied at run time and are not published.
inline constexpr std::uint64_t capture_default_lots = 1;
inline constexpr std::uint64_t capture_max_lots = 5;
inline constexpr std::uint64_t capture_default_sl_paise = 2000;  // 20 points
inline constexpr std::uint64_t capture_min_sl_paise = 500;
inline constexpr std::uint64_t capture_max_sl_paise = 10000;
inline constexpr std::uint64_t capture_first_chase_extra_paise = 500;  // fill + sl + 5.00
inline constexpr std::uint64_t capture_min_hedge_gap_paise = 10000;    // 100 points beyond short
inline constexpr std::string_view capture_product_nrml = "NRML";
inline constexpr std::string_view key_place_static_strings = "LT_STRATEGY_PLACE_STATIC_STRINGS";

inline constexpr std::string_view flag_execute_capture = "--execute-capture";
inline constexpr std::string_view flag_side = "--side";                  // CALL | PUT
inline constexpr std::string_view flag_lots = "--lots";                  // 1..5
inline constexpr std::string_view flag_otm_steps = "--otm-steps";      // 0..5 strikes OTM (default 1; 0 = ATM)
inline constexpr std::uint64_t capture_default_otm_steps = 1;
inline constexpr std::uint64_t capture_max_otm_steps = 5;
inline constexpr std::string_view flag_sl_points = "--sl-points";        // Rupees of premium
inline constexpr std::string_view flag_sl_percent = "--sl-percent";      // 10..200 % of the fill; not with --sl-points
inline constexpr std::uint64_t capture_min_sl_percent = 10;
inline constexpr std::uint64_t capture_max_sl_percent = 200;
inline constexpr std::string_view flag_product_type = "--product-type";  // NRML
// LIVE-TR-023 (Strategy 26): 0 = nearest expiry (default, unchanged), 1 = the next listed expiry.
inline constexpr std::string_view flag_expiry_rank = "--expiry-rank";
inline constexpr std::uint64_t capture_max_expiry_rank = 1;

// OTM+n short strike (n = --otm-steps, default 1): CALL ATM + 50n, PUT ATM - 50n.
// n = 0: the ATM strike.
std::uint64_t capture_short_strike(std::uint64_t atm_paise, CaptureSide side,
                                   std::uint64_t steps = capture_default_otm_steps) noexcept;

// Stop = fill + sl.
std::uint64_t capture_stop_paise(std::uint64_t fill_paise, std::uint64_t sl_paise) noexcept;

// --sl-percent: sl = percent% of the fill, rounded up to the tick (at least one tick).
std::uint64_t capture_sl_from_percent(std::uint64_t fill_paise, std::uint64_t percent,
                                      std::uint64_t tick) noexcept;

// Buy-back: attempt 0 min(LTP + 3.00, fill + sl + 5.00); later LTP + 5.00; up
// to tick.
std::uint64_t capture_buyback_limit(std::uint64_t ltp_paise, std::uint64_t fill_paise,
                                    std::uint64_t sl_paise, std::uint32_t attempt,
                                    std::uint64_t tick) noexcept;

struct CaptureOptions {
    CondorOptions base;  // Every Strategy 1 flag except --execute-condor.
    std::optional<CaptureSide> side;
    std::uint64_t lots{capture_default_lots};
    std::uint64_t otm_steps{capture_default_otm_steps};
    std::uint64_t sl_paise{capture_default_sl_paise};
    std::uint64_t sl_percent{0};  // 0 = use sl_paise.
    std::string product_type{capture_product_nrml};
    std::uint64_t expiry_rank{0};  // LIVE-TR-023: 0 nearest, 1 next.
};

// --side is required. --execute-capture arms a live run (--execute-condor is
// refused). The other flags are parsed and checked as in
// parse_condor_arguments().
std::variant<CaptureOptions, DrillArgFailure>
parse_capture_arguments(std::span<const std::string_view> args) noexcept;

std::string_view capture_usage() noexcept;

class CaptureEnvironment : public CondorEnvironment {
  public:
    // True once the operator asked for an exit (x key). Never blocks.
    [[nodiscard]] bool operator_exit_requested() noexcept override = 0;
};

// Parse, guard, files, plan (dry run: print and stop), credentials, run.
// Returns one of the condor_exit_* codes.
int run_capture_cli(std::span<const std::string_view> args, CaptureEnvironment& environment) noexcept;

}  // namespace live_transport
