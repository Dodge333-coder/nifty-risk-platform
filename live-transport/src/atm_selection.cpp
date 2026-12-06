#include <live_transport/atm_selection.hpp>

namespace live_transport {

namespace {

std::uint64_t gap(std::uint64_t a, std::uint64_t b) noexcept
{
    return a > b ? a - b : b - a;
}

}  // namespace

AtmChoice choose_atm_strike(std::uint64_t spot_atm_paise,
                            std::span<const AtmCandidate> candidates) noexcept
{
    AtmChoice best{spot_atm_paise, false, std::nullopt};
    std::uint64_t best_gap = 0;
    for (const AtmCandidate& c : candidates) {
        if (!c.ce_paise || !c.pe_paise || c.strike_paise == 0) {
            continue;
        }
        const std::uint64_t g = gap(*c.ce_paise, *c.pe_paise);
        bool better = !best.from_prices || g < best_gap;
        if (best.from_prices && g == best_gap) {
            const std::uint64_t d_new = gap(c.strike_paise, spot_atm_paise);
            const std::uint64_t d_old = gap(best.strike_paise, spot_atm_paise);
            better = d_new < d_old || (d_new == d_old && c.strike_paise < best.strike_paise);
        }
        if (better) {
            best.strike_paise = c.strike_paise;
            best.from_prices = true;
            best.synthetic_future_paise = static_cast<std::int64_t>(c.strike_paise) +
                                          static_cast<std::int64_t>(*c.ce_paise) -
                                          static_cast<std::int64_t>(*c.pe_paise);
            best_gap = g;
        }
    }
    return best;
}

}  // namespace live_transport
