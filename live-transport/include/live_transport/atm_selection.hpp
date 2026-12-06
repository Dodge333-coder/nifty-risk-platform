#pragma once

// ATM strike from option prices (Human Owner decision 2026-10-07).
//
// ATM is the strike whose CE and PE last traded prices are closest
// (smallest |CE - PE|): the strike nearest the synthetic future
// (strike + CE - PE), which carries the cost of carry that the index spot
// does not. Candidates are the strikes around the spot-rounded ATM that the
// caller resolves and quotes. Without one fully quoted candidate the
// spot-rounded ATM is kept. Ties go to the strike nearer the spot-rounded
// ATM, then to the lower strike.
//
// Nothing here throws.

#include <cstdint>
#include <optional>
#include <span>

namespace live_transport {

// Strikes either side of the spot-rounded ATM that a caller offers.
inline constexpr std::uint64_t atm_candidate_strikes_each_side = 4;

struct AtmCandidate {
    std::uint64_t strike_paise{0};
    std::optional<std::uint64_t> ce_paise;
    std::optional<std::uint64_t> pe_paise;
};

struct AtmChoice {
    std::uint64_t strike_paise{0};
    bool from_prices{false};  // false: spot-rounded fallback.
    // strike + CE - PE of the chosen strike (from_prices only).
    std::optional<std::int64_t> synthetic_future_paise;
};

AtmChoice choose_atm_strike(std::uint64_t spot_atm_paise,
                            std::span<const AtmCandidate> candidates) noexcept;

}  // namespace live_transport
