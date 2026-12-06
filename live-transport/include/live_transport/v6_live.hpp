#pragma once

// live_v6: the V6 ITM spike layer as one resident process for the day
// (LIVE-TR-020; design goal: everything, from signal generation to execution,
// under 1 s). Started once in the morning:
//
//   Dhan feed (own websocket: index TICKER + options FULL, OI and depth)
//     -> v6::SignalEngine (trigger, features, confidence score; v6_signal.hpp)
//     -> ItmScalpExecutor (BUY, stop / trail / time exit, SELL; itm_scalp.hpp)
//     -> session gateway pipe (connected once; no login per trade)
//
// No Python, no process launch, no file poll in the path from a tick to an
// order. Files are read at start-up (masters, health spot, V6 config), the
// two page control files every 250 ms between feed passes, and the state file
// is written at phase changes (itm_scalp.hpp).
//
// Modes: --dry-run (plan only: config, masters, universe; no credential, no
// feed), --shadow (feed + signals logged, no REST transport, no order), and
// --execute-v6 (live orders; guarded like every engine).
//
// Nothing here throws.

#include <live_transport/itm_scalp.hpp>
#include <live_transport/v6_signal.hpp>
#include <live_transport/win_dhan_feed_transport.hpp>

#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <variant>

namespace live_transport {

// ---------------------------------------------------------------------------
// Feed packets (Dhan v2 binary, little endian; offsets as the recorder parses them)
// ---------------------------------------------------------------------------

enum class V6PacketKind : std::uint8_t {
    NONE = 0,        // Not a price packet (previous close, market status, ...).
    PRICE = 1,       // Ticker / quote / full: LTP, and for FULL the OI and best bid / ask.
    OI = 2,          // Open interest packet.
    DISCONNECT = 3,  // Server disconnect (reason in `oi`).
    MALFORMED = 4,
};

struct V6Packet {
    V6PacketKind kind{V6PacketKind::NONE};
    std::uint8_t segment{0};
    std::uint32_t security_id{0};
    double ltp{0.0};  // Rupees; 0 when not in the packet.
    double bid{0.0};
    double ask{0.0};
    double oi{-1.0};  // < 0 when not in the packet.
};

// Decodes the packet starting at `offset` and moves `offset` past it (by its
// declared length). False at the end of `bytes`; a malformed packet is
// returned as MALFORMED and ends the message.
bool next_v6_packet(std::span<const std::uint8_t> bytes, std::size_t& offset, V6Packet& out) noexcept;

// ---------------------------------------------------------------------------
// Host (process side; faked in the offline tests)
// ---------------------------------------------------------------------------

class V6Host {
  public:
    virtual ~V6Host() = default;
    virtual std::variant<WinDhanFeedTransport::Credentials, DrillCredentialFailure>
    take_feed_credentials() noexcept = 0;
    // Creates the feed transport and starts it with all `subscriptions` on one connection.
    virtual bool open_feed(const StreamConfig& config, DhanVocabulary vocabulary,
                           WinDhanFeedTransport::Credentials credentials,
                           std::span<const trading_platform::adapters::DhanFeedSubscription> subscriptions) noexcept = 0;
    virtual std::optional<trading_platform::adapters::DhanFeedFrame> poll_feed() noexcept = 0;
    virtual void close_feed() noexcept = 0;
    // Milliseconds since local (IST) midnight.
    [[nodiscard]] virtual std::int64_t ist_ms() noexcept = 0;
    // Pause when there is nothing to do (about 1 ms in the process).
    virtual void idle() noexcept = 0;
};

inline constexpr std::string_view flag_execute_v6 = "--execute-v6";
inline constexpr std::string_view flag_v6_shadow = "--shadow";
inline constexpr std::string_view flag_v6_config = "--v6-config";
inline constexpr std::string_view flag_v6_strikes_each_side = "--strikes-each-side";  // 6..20, default 12
inline constexpr std::string_view flag_v6_max_premium = "--max-premium";              // Rupees, default 500
inline constexpr std::string_view flag_v6_index_security_id = "--index-security-id";  // Default 13 (NIFTY 50)
// Strategy P&L page controls. STOP / START: while this
// file carries today's date no new entry is sent (signals are still logged; an open position
// stays managed). Exit: the page writes the run kill file (--LT_RUN_KILL_FILE); V6 closes the
// open position, marks the file handled and keeps trading (not a stop for the day).
inline constexpr std::string_view flag_v6_pause_file = "--v6-pause-file";
// Expiry rule: on expiry day only, the call WALL = the CE strike above the index with the most OI at
// v6_wall_at_ms. The first index tick >= wall + v6_wall_break_pts up to v6_wall_last_ms buys
// v6_wall_itm_strikes ITM calls, v6_wall_lots lots; stop v6_wall_stop_paise on the bid, no trail, no
// target, held to the exit time. Calls only (downside breaks are logged). One per day; waits while a
// scalp is open (until v6_wall_last_ms); not counted in the scalp loser stop; page STOP / Exit and kill apply.
// off | log (signal logged, no order) | live.
inline constexpr std::string_view flag_v6_expiry_rule = "--expiry-rule";

// Illustrative default; production values are supplied at run time and are not published.
inline constexpr std::uint32_t v6_default_strikes_each_side = 12;
inline constexpr std::uint64_t v6_default_max_premium_paise = 50000;
inline constexpr std::uint32_t v6_default_index_security_id = 13;
inline constexpr std::uint8_t v6_index_segment = 0;      // IDX_I
inline constexpr std::int64_t v6_feed_quiet_ms = 5000;   // Log FEED_QUIET after this long without a packet.
inline constexpr std::int64_t v6_heartbeat_ms = 60000;   // One status line a minute.
inline constexpr std::int64_t v6_control_check_ms = 250; // Page STOP / START and Exit files.
// Expiry rule. Illustrative default; production values are supplied at run time and are not published.
inline constexpr std::int64_t v6_wall_at_ms = 46800000;    // 13:00:00 IST
inline constexpr std::int64_t v6_wall_last_ms = 52200000;  // 14:30:00 IST
inline constexpr double v6_wall_break_pts = 10.0;
inline constexpr int v6_wall_itm_strikes = 1;
inline constexpr std::uint64_t v6_wall_lots = 1;
inline constexpr std::uint64_t v6_wall_stop_paise = 2000;

std::string_view v6_usage() noexcept;

// Exit codes as the other engines: 0 day done and flat, 1 never connected / no
// trade possible, 2 refused before any order, 3 setup failure, 4 MANUAL.
int run_v6_cli(std::span<const std::string_view> args, CondorEnvironment& environment, V6Host& host) noexcept;

}  // namespace live_transport
