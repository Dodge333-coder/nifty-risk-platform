#pragma once

// Gateway test probe (Human Owner request 2026-10-07): BUY 1 lot of a ~2% OTM
// call (--side=CALL) or put (--side=PUT), hold it, SELL it on the kill switch,
// the operator's x key, the exit time, or a stale feed. Used to prove that
// several strategies trade at once through the XTS session gateway and that
// the kill switch closes everything. Long only: the most it can lose is the
// premium paid.
//
//   strike = (spot x (1 +- otm)) rounded half up to 50 points; nearest expiry.
//   BUY limit LTP + 0.50 (filled within 5 s, else cancelled; nothing held).
//   SELL max(LTP - 0.30, 0.05), then 0.05, up to 3 attempts.
//   Product: --product-type (NRML only) must be in the order's static strings.
//
// Built only into live_gateway_probe and its test. Nothing here throws.

#include <live_transport/vol_capture.hpp>

#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <variant>

namespace live_transport {

inline constexpr std::uint64_t probe_default_otm_bp = 200;  // 2.00 %
inline constexpr std::uint64_t probe_max_otm_bp = 1000;     // 10 %
inline constexpr std::uint64_t probe_default_lots = 1;
inline constexpr std::uint64_t probe_max_lots = 2;
inline constexpr std::uint64_t probe_entry_add_paise = 50;  // BUY at LTP + 0.50

inline constexpr std::string_view flag_execute_probe = "--execute-probe";
inline constexpr std::string_view flag_otm_bp = "--otm-bp";  // basis points of spot

// (spot x (1 + otm)) for a call, (spot x (1 - otm)) for a put, rounded half
// up to the 50-point strike step.
std::uint64_t probe_strike_paise(std::uint64_t spot_paise, CaptureSide side,
                                 std::uint64_t otm_bp) noexcept;

struct ProbeOptions {
    CondorOptions base;
    std::optional<CaptureSide> side;
    std::uint64_t lots{probe_default_lots};
    std::uint64_t otm_bp{probe_default_otm_bp};
    std::string product_type{capture_product_nrml};
};

std::variant<ProbeOptions, DrillArgFailure>
parse_probe_arguments(std::span<const std::string_view> args) noexcept;

std::string_view probe_usage() noexcept;

int run_probe_cli(std::span<const std::string_view> args, CaptureEnvironment& environment) noexcept;

}  // namespace live_transport
