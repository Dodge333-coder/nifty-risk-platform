#pragma once

// V6 signal engine: an ITM spike layer decided in-process so that a tick becomes an order in well
// under a second.
//
// Design:
//   trigger  the index moves >= `points` over `window_s` seconds on the 100 ms grid (rising edge),
//            with a cooldown per direction, inside an entry window.
//   strike   ATM -/+ `itm_steps` strikes: CALL on an up move, PUT on a down move.
//   score    average percentile, against a frozen reference pool supplied in the config file, of
//            oi_flow15, pcr_chg15, trend15, oi_flow5 and iv_chg60; trade only if score >= cut.
//   book     one position at a time, lots per side from the config, no new entry after
//            `max_losers_per_day` losing trades in the day.
//
// The engine is pure: no I/O, no clock, no allocation after init(). The caller feeds index ticks,
// option quotes (bid, ask, open interest) and a 100 ms timer, all stamped in IST milliseconds of the
// day, and gets back at most one Signal per call. Nothing throws.

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace live_transport::v6 {

inline constexpr std::int64_t session_open_ms = (9 * 3600 + 15 * 60) * 1000;  // 09:15:00 IST
inline constexpr std::int32_t session_steps = 225'000;                          // 100 ms steps to 15:30
inline constexpr std::int32_t session_seconds = 22'500;
inline constexpr std::size_t feature_count = 5;

// Feature order of the score.
enum class Feature : std::uint8_t { OI_FLOW15 = 0, PCR_CHG15 = 1, TREND15 = 2, OI_FLOW5 = 3, IV_CHG60 = 4 };
inline constexpr std::array<const char*, feature_count> feature_names{
    "oi_flow15", "pcr_chg15", "trend15", "oi_flow5", "iv_chg60"};

// Illustrative default; production values are supplied at run time and are not published.
struct Config {
    std::int32_t window_s{60};
    double points{30.0};
    std::int32_t cooldown_s{120};
    std::int64_t entry_from_ms{(9 * 3600 + 30 * 60) * 1000};
    std::int64_t entry_to_ms{(15 * 3600 + 0 * 60) * 1000};
    std::int32_t itm_steps{1};
    std::int32_t strike_step{50};
    std::int32_t put_lots{1};
    std::int32_t call_lots{1};
    std::int32_t max_losers_per_day{2};
    std::int32_t oi_window_strikes{2};
    double cut{0.0};
    std::array<std::vector<double>, feature_count> pool{};  // sorted ascending
};

// Parses the "key value" / "pool <feature> v..." config text. Unknown keys are
// errors (a typo must not silently fall back to a default). nullopt + `error` on failure.
std::optional<Config> parse_config(const std::string& text, std::string& error) noexcept;

struct Instrument {
    std::int32_t strike{0};
    bool call{false};
    std::int32_t security_id{0};
};

struct Features {
    std::array<double, feature_count> v{};  // NaN when not computable
};

struct Signal {
    std::int32_t step{0};  // 100 ms step since 09:15:00
    std::int32_t dir{0};   // +1 up (CALL), -1 down (PUT)
    double spot{0.0};
    std::int32_t strike{0};
    std::int32_t security_id{0};  // 0 if the strike is not in the universe (signal not tradeable)
    Features features{};
    double score{0.0};
    bool confident{false};  // score >= cut
    bool take{false};       // confident, tradeable, not busy, losers below the cap
    std::int32_t lots{0};
};

class SignalEngine {
  public:
    // `dte_days`: calendar days from today to the expiry (expiry closes 15:30). False if the
    // config is unusable (empty pool, bad window) or the universe is empty.
    bool init(const Config& config, std::vector<Instrument> universe, std::int32_t dte_days) noexcept;

    // Index last traded price. May return a signal.
    std::optional<Signal> on_index(std::int64_t ist_ms, double price) noexcept;
    // Option quote: any of bid/ask/oi may be NaN (not in this packet). May return a signal (the quote
    // can close a step that had no index tick).
    std::optional<Signal> on_option(std::int32_t security_id, std::int64_t ist_ms, double bid, double ask, double oi) noexcept;
    // Timer: call at least every 100 ms; evaluates steps without an index tick (the 30 s reference
    // slides even when the price does not move). May return a signal.
    std::optional<Signal> on_timer(std::int64_t ist_ms) noexcept;

    // Book state owned by the executor.
    void set_busy(bool busy) noexcept { busy_ = busy; }
    void on_trade_closed(double pnl_rupees) noexcept;
    [[nodiscard]] std::int32_t losers() const noexcept { return losers_; }
    [[nodiscard]] bool busy() const noexcept { return busy_; }

    // Score of a feature vector against the pool (exposed for tests and the parity tool).
    [[nodiscard]] double score(const Features& f) const noexcept;
    [[nodiscard]] double atm_iv(std::int32_t second, double spot) const noexcept;

  private:
    std::optional<Signal> advance_to(std::int32_t step, bool have_price, double price) noexcept;
    std::optional<Signal> evaluate(std::int32_t step) noexcept;
    [[nodiscard]] bool cond(std::int32_t step, std::int32_t dir) const noexcept;
    void close_second(std::int32_t second) noexcept;
    Signal make_signal(std::int32_t step, std::int32_t dir) noexcept;
    [[nodiscard]] std::int32_t index_of(std::int32_t strike, bool call) const noexcept;

    Config cfg_{};
    std::vector<Instrument> universe_;
    std::int32_t dte_days_{0};
    bool ready_{false};

    std::vector<double> spot_;         // per 100 ms step, forward filled up to last_step_
    std::vector<double> s1_;           // per second, last spot of the second
    std::vector<double> iva_;          // per second, ATM IV (forward filled)
    std::vector<double> oi_;           // [inst][second], forward filled
    std::vector<double> bid_, ask_, oi_now_;
    std::int32_t last_step_{-1};
    std::int32_t last_second_{-1};
    double price_{0.0};
    bool have_price_{false};
    std::array<bool, 2> fired_in_step_{};
    std::array<std::int32_t, 2> last_fire_{-1'000'000'000, -1'000'000'000};
    bool busy_{false};
    std::int32_t losers_{0};
};

}  // namespace live_transport::v6
