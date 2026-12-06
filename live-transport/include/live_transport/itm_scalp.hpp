#pragma once

// V6 ITM spike scalp executor (LIVE-TR-020; design goal: everything, from
// signal generation to execution, under 1 s).
//
// A long-only executor for one option position at a time. The signal side
// (the V6 brain, outside this file) decides side, strike, and lots; this
// executor buys, manages the exit, and sells. It runs inside a resident
// process on a transport that is already connected (gateway client pipe):
// no process launch, no master load, no login per trade.
//
//   Entry: BUY limit = ask + entry add (LTP + entry add when there is no ask),
//          up to the tick. Refused when the premium (ask, else LTP) is above
//          the trade's max premium, the quote is stale, the kill switch or
//          run kill file is active, outside 09:15..exit time, or after a
//          MANUAL. Unfilled after the fill window: cancelled; a partial fill
//          is held as the position.
//   Exit:  E = the average fill. Trigger price = bid (LTP when there is no
//          bid). Stop at E - stop; once the peak reaches E + trail arm the
//          stop trails at max(E - stop, peak - trail). Optional target. Time
//          exit after max hold; hard exit at the exit time; kill switch, run
//          kill file, operator key, stale feed.
//   SELL:  bid - sub (LTP - sub when there is no bid), then - 2 x sub, then
//          - 5.00 per try; floor 0.05; down to the tick. Each try lives
//          itm_exit_window, then is cancelled and re-priced. Anything still
//          open after the last try: MANUAL.
//   Any uncertain order (LIVE-TR-017 rules: an unknown placement is resolved
//   by its tag in the book first) ends in MANUAL: no further entries; the
//   process should exit 4 at the end of the day.
//
// Event driven: the host calls on_tick() for every quote it receives and
// poll() at least every 50 ms. Neither sleeps. The order book is read only
// while an order is working (every book_poll), never while holding.
//
// The state file is written at every phase change (FLAT, ENTRY_SENT, HOLDING,
// EXITING, MANUAL): before the entry order is sent, after an exit order is
// sent. Output holds sides, strikes, prices, quantities, HTTP statuses, and
// error names; never a credential, token, order id, order tag, or
// instrument id.
//
// Nothing here throws.

#include <live_transport/vol_capture.hpp>

#include <array>
#include <chrono>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace live_transport {

enum class ItmSide : std::uint8_t {
    CALL = 0,
    PUT = 1,
};

std::string_view to_string(ItmSide v) noexcept;

inline constexpr std::uint64_t itm_max_lots = 3;
inline constexpr std::uint64_t itm_default_entry_add_paise = 50;   // + Rs 0.50
inline constexpr std::uint64_t itm_max_entry_add_paise = 200;      // + Rs 2.00
inline constexpr std::uint64_t itm_default_exit_sub_paise = 50;    // - Rs 0.50
inline constexpr std::uint64_t itm_min_exit_sub_paise = 5;
inline constexpr std::uint64_t itm_max_exit_sub_paise = 500;
inline constexpr std::uint64_t itm_exit_far_sub_paise = 500;       // Try 3 on: - Rs 5.00
inline constexpr std::uint64_t itm_min_premium_paise = 100;        // --entry-max-premium envelope
inline constexpr std::uint64_t itm_max_premium_paise = 200000;     // Rs 2000
inline constexpr std::uint32_t itm_default_exit_tries = 4;
inline constexpr std::uint32_t itm_max_exit_tries = 10;
inline constexpr std::chrono::milliseconds itm_default_entry_fill{5000};
inline constexpr std::chrono::milliseconds itm_max_entry_fill{30000};
inline constexpr std::chrono::milliseconds itm_exit_window{2000};
inline constexpr std::chrono::milliseconds itm_default_book_poll{100};
inline constexpr std::chrono::milliseconds itm_min_book_poll{20};
inline constexpr std::chrono::milliseconds itm_max_book_poll{2000};
inline constexpr std::chrono::milliseconds itm_kill_check_every{250};
inline constexpr std::chrono::milliseconds itm_hold_log_every{5000};
// Illustrative default; production values are supplied at run time and are not published.
inline constexpr std::uint32_t itm_default_exit_minute = 15 * 60 + 15;
inline constexpr std::uint32_t itm_default_stale_limit_s = 10;
inline constexpr std::size_t itm_quote_slots = 64;  // Quotes cached for entries (no allocation).

// ---------------------------------------------------------------------------
// Pure exit rule (integer paise)
// ---------------------------------------------------------------------------

enum class ItmExitReason : std::uint8_t {
    NONE = 0,
    STOP = 1,
    TRAIL = 2,
    TARGET = 3,
    TIME = 4,       // Max hold reached.
    EXIT_TIME = 5,  // The day's exit time (or no clock).
    KILL = 6,       // Account kill switch.
    RUN_KILL = 7,   // This process's run kill file.
    KEY = 8,        // Operator x key.
    STALE = 9,      // No quote for the position within the stale limit.
};

std::string_view to_string(ItmExitReason v) noexcept;

// Illustrative default; production values are supplied at run time and are not published.
struct ItmExitRule {
    std::uint64_t stop_paise{1000};       // E - 10.00
    std::uint64_t trail_arm_paise{1500};  // Trail armed at peak >= E + 15.00
    std::uint64_t trail_paise{1000};      // Trail 10.00 behind the peak; 0 = no trail
    std::uint64_t target_paise{0};        // 0 = no target
    std::chrono::milliseconds max_hold{900000};
};

struct ItmTrail {
    std::uint64_t entry_paise{0};
    std::uint64_t peak_paise{0};
    std::uint64_t stop_paise{0};
    bool armed{false};
};

ItmTrail itm_trail_start(std::uint64_t entry_paise, const ItmExitRule& rule) noexcept;

// Updates peak and stop with `price_paise`, then: TARGET at E + target, STOP
// or TRAIL (armed) at or below the stop, TIME once `held` reaches max hold;
// else NONE.
ItmExitReason itm_on_price(ItmTrail& trail, const ItmExitRule& rule, std::uint64_t price_paise,
                           std::chrono::milliseconds held) noexcept;

// BUY: (ask, else LTP) + add, up to the tick. 0 when neither is known.
std::uint64_t itm_entry_limit(std::uint64_t ltp_paise, std::uint64_t ask_paise,
                              std::uint64_t add_paise, std::uint64_t tick) noexcept;

// SELL try `attempt`: reference - sub, - 2 x sub, then - 5.00; at least 0.05;
// down to the tick (at least one tick).
std::uint64_t itm_exit_limit(std::uint64_t reference_paise, std::uint32_t attempt,
                             std::uint64_t sub_paise, std::uint64_t tick) noexcept;

// ---------------------------------------------------------------------------
// Instruments: loaded once at start-up
// ---------------------------------------------------------------------------

// The day's expiry, strikes center +- n x 50 points, CE and PE, each checked
// (lot size, tick, ids) as every strategy does. Lookups never allocate.
struct ItmInstrumentTable {
    std::string expiry;
    std::vector<MappedInstrument> instruments;

    [[nodiscard]] const MappedInstrument* find(std::uint64_t strike_paise, ItmSide side) const noexcept;
    [[nodiscard]] const MappedInstrument* find_security(std::uint64_t dhan_security_id) const noexcept;
};

std::optional<ItmInstrumentTable>
build_itm_instrument_table(const InstrumentMapper& mapper, const std::string& underlying,
                           const std::string& expiry, std::uint64_t center_strike_paise,
                           std::uint32_t strikes_each_side, std::uint64_t tick) noexcept;

// ---------------------------------------------------------------------------
// Plan
// ---------------------------------------------------------------------------

struct ItmScalpParams {
    std::uint64_t entry_add_paise{itm_default_entry_add_paise};
    std::chrono::milliseconds entry_fill{itm_default_entry_fill};
    std::uint64_t exit_sub_paise{itm_default_exit_sub_paise};
    std::uint32_t exit_tries{itm_default_exit_tries};
    std::chrono::milliseconds exit_window{itm_exit_window};
    std::chrono::milliseconds book_poll{itm_default_book_poll};
    ItmExitRule rule;
    std::uint64_t max_lots{itm_max_lots};
};

struct ItmScalpPlan {
    // orders, price_field, tick_paise, exit_minute, stale_limit_s, state_file,
    // tag_seed, kill_file, run_kill_file, uncertain_resolve are used.
    CondorPlan base;
    RestConfig rest;
    ItmScalpParams params;
};

struct ItmPlanInputs {
    std::string rest_base_uri;
    std::string session_path;
    std::string orders_path;
    std::string place_path;
    std::string cancel_path;
    std::uint64_t tick_paise{5};
    std::string state_file;
    std::uint32_t exit_minute{itm_default_exit_minute};
    std::uint32_t stale_limit_s{itm_default_stale_limit_s};
    std::uint64_t tag_seed{0};
};

// REST config, vocabularies, targets, book price field, kill files, resolve
// window, tag prefix; productType:NRML must be in the place static strings
// (else INVALID_VALUE on LT_STRATEGY_PLACE_STATIC_STRINGS).
std::variant<ItmScalpPlan, ConfigError> load_itm_plan(const ConfigSource& source,
                                                      const ItmPlanInputs& inputs,
                                                      const ItmScalpParams& params) noexcept;

// ---------------------------------------------------------------------------
// Executor
// ---------------------------------------------------------------------------

enum class ItmPhase : std::uint8_t {
    FLAT = 0,
    ENTRY_SENT = 1,
    HOLDING = 2,
    EXITING = 3,
    MANUAL = 4,  // A position or order may remain; no further entries.
};

std::string_view to_string(ItmPhase v) noexcept;

enum class ItmRefusal : std::uint8_t {
    NONE = 0,  // The BUY was sent (or its outcome is being resolved).
    BUSY = 1,  // A position or order is already working.
    MANUAL = 2,
    KILL = 3,
    RUN_KILL = 4,
    WINDOW = 5,  // Before 09:15, at or after the exit time, or no clock.
    LOTS = 6,
    NO_QUOTE = 7,
    STALE_QUOTE = 8,
    PREMIUM = 9,
    NOT_LOGGED_IN = 10,
    NOT_SENT = 11,  // The BUY never left (nothing placed).
};

std::string_view to_string(ItmRefusal v) noexcept;

struct ItmEntry {
    ItmSide side{ItmSide::CALL};
    MappedInstrument instrument;  // From ItmInstrumentTable.
    std::uint64_t lots{1};
    std::uint64_t max_premium_paise{0};
    // Exit rule for this trade only (V6 expiry rule); the plan's rule when empty.
    std::optional<ItmExitRule> rule;
};

struct ItmStatus {
    ItmPhase phase{ItmPhase::FLAT};
    ItmSide side{ItmSide::CALL};
    std::uint64_t strike_paise{0};
    std::uint64_t open_qty{0};
    std::uint64_t entry_paise{0};
    std::uint64_t peak_paise{0};
    std::uint64_t stop_paise{0};
    std::uint32_t trades{0};          // Completed round trips.
    std::uint32_t not_filled{0};      // Entries cancelled with nothing filled.
    std::int64_t realised_paise{0};   // Before charges, all trades today.
    ItmExitReason last_exit{ItmExitReason::NONE};
};

class ItmScalpExecutor {
  public:
    using TimePoint = std::chrono::steady_clock::time_point;

    // `plan` must outlive the executor. Copies the order plan (may throw on
    // allocation failure; construct it at start-up).
    ItmScalpExecutor(const ItmScalpPlan& plan, trading_platform::adapters::HttpTransportPort& rest,
                     CondorEnvironment& environment);

    // Once per process (the gateway answers it locally). Writes the state file FLAT.
    bool login(const DrillRestCredentials& credentials) noexcept;

    // Sends the BUY at once from the cached quote of the instrument.
    ItmRefusal enter(const ItmEntry& entry, TimePoint now) noexcept;

    // A quote (paise; 0 = not known). Cached for entries; for the position it
    // drives the exit rule and may send the SELL at once.
    void on_tick(std::uint64_t security_id, std::uint64_t ltp_paise, std::uint64_t bid_paise,
                 std::uint64_t ask_paise, TimePoint now) noexcept;

    // Order waits, time exits, kill files, operator key, stale feed. Call at
    // least every 50 ms; it never sleeps.
    void poll(TimePoint now) noexcept;

    // Close the position now (host-driven: shutdown, operator).
    void request_exit(ItmExitReason reason, TimePoint now) noexcept;

    [[nodiscard]] ItmStatus status() const noexcept;
    // Process exit code at the end of the day: MANUAL -> condor_exit_manual_action, else pass.
    [[nodiscard]] int exit_code() const noexcept;

  private:
    struct Quote {
        std::uint64_t security_id{0};
        std::uint64_t ltp{0};
        std::uint64_t bid{0};
        std::uint64_t ask{0};
        TimePoint at{};
    };

    enum class Placed : std::uint8_t { OK, REFUSED, NOT_SENT, UNCERTAIN, NOT_PLACED };
    enum class Stage : std::uint8_t { WAIT_FILL, RESOLVING, CANCELLING };

    struct Working {
        bool active{false};
        bool buy{true};
        std::uint64_t quantity{0};
        std::uint64_t limit_paise{0};
        std::string tag;
        Placed placed{Placed::NOT_SENT};
        std::optional<CanaryOrderId> order_id;
        std::optional<CanaryBookEntry> entry;
        std::optional<std::uint64_t> average_paise;
        std::uint32_t good_reads{0};
        std::uint32_t reads_at_resolve{0};
        bool last_read_ok{false};
        std::uint32_t deadline_retries{0};
        Stage stage{Stage::WAIT_FILL};
        TimePoint deadline{};
    };

    trading_platform::adapters::HttpResult send(trading_platform::adapters::HttpRequest& request);
    void place(Working& w, std::uint64_t xts_instrument_id);
    bool read_book();
    void cancel(Working& w);
    void advance_order(TimePoint now);
    void finish_entry(bool certain, TimePoint now);
    void finish_exit(bool certain, TimePoint now);
    void start_exit(ItmExitReason reason, TimePoint now);
    void send_sell(TimePoint now);
    void go_manual(std::string_view why);
    [[nodiscard]] const Quote* quote(std::uint64_t security_id) const noexcept;
    void persist(ItmPhase phase);
    void log(std::string line);

    const ItmScalpPlan& plan_;
    trading_platform::adapters::HttpTransportPort& rest_;
    CondorEnvironment& env_;
    StrategyPlan order_plan_;
    std::optional<Credential> token_;
    std::array<Quote, itm_quote_slots> quotes_{};
    std::size_t next_slot_{0};

    ItmPhase phase_{ItmPhase::FLAT};
    ItmEntry position_{};
    std::uint64_t ordered_qty_{0};
    std::uint64_t open_qty_{0};
    std::uint64_t bought_qty_{0};
    std::int64_t trade_realised_{0};
    ItmTrail trail_{};
    ItmExitRule rule_{};  // The open trade's exit rule (entry.rule or the plan's).
    TimePoint held_since_{};
    TimePoint last_hold_log_{};
    TimePoint next_book_at_{};
    TimePoint next_kill_check_{};
    ItmExitReason pending_exit_{ItmExitReason::NONE};
    ItmExitReason exit_reason_{ItmExitReason::NONE};
    std::uint32_t exit_attempt_{0};
    Working working_;
    bool run_killed_{false};
    std::uint64_t tag_counter_{0};
    ItmStatus totals_{};
};

// ---------------------------------------------------------------------------
// Standalone tool (live_itm_scalp): one trade, prices from --ltp-file
// ---------------------------------------------------------------------------

inline constexpr std::string_view flag_execute_itm = "--execute-itm";
inline constexpr std::string_view flag_itm_strike = "--strike";                 // Points, on the 50 grid
inline constexpr std::string_view flag_entry_limit_add = "--entry-limit-add";   // Rupees 0..2.00
inline constexpr std::string_view flag_entry_fill_s = "--entry-fill-s";         // 1..30
inline constexpr std::string_view flag_entry_max_premium = "--entry-max-premium";  // Rupees, required
inline constexpr std::string_view flag_stop_pts = "--stop-pts";
inline constexpr std::string_view flag_trail_arm_pts = "--trail-arm-pts";
inline constexpr std::string_view flag_trail_pts = "--trail-pts";
inline constexpr std::string_view flag_target_pts = "--target-pts";
inline constexpr std::string_view flag_max_hold_s = "--max-hold-s";
inline constexpr std::string_view flag_exit_limit_sub = "--exit-limit-sub";
inline constexpr std::string_view flag_exit_tries = "--exit-tries";
inline constexpr std::string_view flag_book_poll_ms = "--book-poll-ms";

struct ItmOptions {
    CondorOptions base;  // Every Strategy 1 flag except --execute-condor.
    std::optional<ItmSide> side;
    std::uint64_t strike_paise{0};
    std::uint64_t lots{1};
    std::uint64_t max_premium_paise{0};
    std::string product_type{"NRML"};
    ItmScalpParams params;
};

// --side, --strike, --entry-max-premium are required. --execute-itm arms a
// live run (--execute-condor is refused). --exit-time defaults to 15:15 and
// --stale-limit-s to 10 here.
std::variant<ItmOptions, DrillArgFailure>
parse_itm_arguments(std::span<const std::string_view> args) noexcept;

std::string_view itm_usage() noexcept;

// Parse, guard, masters (once), plan (dry run: print, time a state write,
// stop), credentials, transport, one trade. Exit codes: condor_exit_pass (0)
// trade done and flat; condor_exit_failed (1) entry not filled, flat;
// condor_exit_refused (2) refused before any order; condor_exit_setup_failed
// (3); condor_exit_manual_action (4).
int run_itm_cli(std::span<const std::string_view> args, CondorEnvironment& environment) noexcept;

}  // namespace live_transport
