// demo_risk_dashboard: an offline rendering of the risk surveillance
// dashboard (LIVE-TR-007) for a SYNTHETIC NIFTY option book.
//
// Everything shown is invented: the spot, the contracts, the fills, the
// prices, and the margin figures. Nothing is read from a file, an
// environment variable, a broker, or a network; no transport is created and
// no credential exists. The page is built by the same library code the live
// binary uses: Black-Scholes prices and implied vols (black_scholes,
// implied_vol), the portfolio analytics (compute_portfolio_risk: Greeks,
// delta-normal VaR, the full-revaluation stress grid, and the SPAN-style
// margin estimate), and the two renderers (render_dashboard,
// render_dashboard_html).
//
//   demo_risk_dashboard [<output .html path>]
//
// Writes the HTML page (default: dashboard_demo.html in the current
// directory) and prints the console frame to standard output. Exit status 0
// on success, 1 if the page could not be written.

#include <live_transport/instrument_mapper.hpp>
#include <live_transport/risk_dashboard.hpp>

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <optional>
#include <string>
#include <vector>

namespace {

using namespace live_transport;

// 2026-03-02 (a Monday) 11:45:00 IST = 06:15:00 UTC. Synthetic.
constexpr std::int64_t now_utc_seconds = 1'772'432'100;
constexpr const char* expiry_date = "2026-03-10";
constexpr double spot = 24'512.35;
constexpr std::uint32_t lot_size = 65;

// A simple synthetic smile: 13.2% at the money, rising away from it, puts
// richer than calls.
double smile_vol(double strike, OptionType type)
{
    const double moneyness = (strike - spot) / spot;
    const double skew = type == OptionType::PUT ? -0.9 : -0.35;
    return 0.132 + skew * moneyness + 2.5 * moneyness * moneyness;
}

struct Leg {
    const char* tag;
    double strike;
    OptionType type;
    std::int64_t lots;   // Negative: sold.
    double entry_shift;  // Entry price = market price x (1 + shift).
};

struct ClosedLeg {
    const char* tag;
    double strike;
    OptionType type;
    std::int64_t lots;
    double buy_avg;
    double sell_avg;
};

// "IRONFLY 24500 CE": the generic strategy tag, then the leg (short enough
// for the console frame's symbol column).
std::string symbol(const char* tag, double strike, OptionType type)
{
    char text[64];
    std::snprintf(text, sizeof text, "%s %.0f %s", tag, strike,
                  type == OptionType::CALL ? "CE" : "PE");
    return text;
}

MappedInstrument contract(double strike, OptionType type, std::uint64_t id)
{
    MappedInstrument m;
    m.key = OptionContractKey{"NIFTY", expiry_date,
                              static_cast<std::uint64_t>(std::llround(strike * 100.0)), type};
    m.dhan_security_id = id;  // Synthetic placeholder; never shown.
    m.xts_instrument_id = id;
    m.lot_size = lot_size;
    m.tick_size_paise = 5;
    return m;
}

// The market price of a contract on the synthetic smile, rounded to the
// 0.05 tick.
double market_price(double strike, OptionType type, double years)
{
    const auto g = black_scholes(
        OptionInputs{spot, strike, years, risk_default_rate, smile_vol(strike, type), type});
    const double price = g ? g->price : 0.05;
    return std::max(0.05, std::round(price * 20.0) / 20.0);
}

double tick(double price)
{
    return std::round(price * 20.0) / 20.0;
}

}  // namespace

int main(int argc, char** argv)
{
    const std::string out_path = argc > 1 ? argv[1] : "dashboard_demo.html";
    const std::optional<double> years = years_to_expiry(now_utc_seconds, expiry_date);
    if (!years) {
        std::fprintf(stderr, "error: bad synthetic expiry date\n");
        return 1;
    }

    // A short iron fly around 24,500 (2 lots), a 1-lot short strangle, and a
    // strangle leg closed earlier in the day. Entry shifts > 0 on the short
    // legs mean they were sold higher than they trade now.
    const std::vector<Leg> legs{
        {"IRONFLY", 24'500, OptionType::CALL, -2, 0.11},
        {"IRONFLY", 24'500, OptionType::PUT, -2, 0.09},
        {"IRONFLY", 24'800, OptionType::CALL, 2, 0.14},
        {"IRONFLY", 24'200, OptionType::PUT, 2, 0.12},
        {"STRANGLE", 24'900, OptionType::CALL, -1, 0.18},
        {"STRANGLE", 24'100, OptionType::PUT, -1, -0.06},
    };
    const std::vector<ClosedLeg> closed{
        {"STRANGLE", 24'150, OptionType::PUT, 1, 74.10, 88.35},
    };

    DashboardView view;
    view.now_utc_seconds = now_utc_seconds;
    view.refresh = 42;
    view.spot_status = SpotStatus::FRESH;
    view.spot = spot;
    view.strike_step = 50.0;
    view.ansi = false;
    view.stopped = false;  // true would add a "Dashboard stopped" banner.
    view.title = "Risk Surveillance - synthetic demo book";

    std::uint64_t next_id = 1'000;
    for (const Leg& leg : legs) {
        const double ltp = market_price(leg.strike, leg.type, *years);
        const double entry = tick(ltp * (1.0 + leg.entry_shift));
        RiskPosition p;
        p.instrument_id = next_id;
        p.symbol = symbol(leg.tag, leg.strike, leg.type);
        p.segment = "OPT";
        p.net_qty = leg.lots * static_cast<std::int64_t>(lot_size);
        if (p.net_qty < 0) {
            p.sell_qty = -p.net_qty;
            p.sell_avg = entry;
            p.buy_qty = 0;
        } else {
            p.buy_qty = p.net_qty;
            p.buy_avg = entry;
            p.sell_qty = 0;
        }
        p.net_avg = entry;
        view.inputs.push_back(PositionInput{p, contract(leg.strike, leg.type, next_id), ltp,
                                            std::chrono::seconds{1}});
        ++next_id;
    }
    for (const ClosedLeg& leg : closed) {
        RiskPosition p;
        p.instrument_id = next_id;
        p.symbol = symbol(leg.tag, leg.strike, leg.type);
        p.segment = "OPT";
        const std::int64_t qty = leg.lots * static_cast<std::int64_t>(lot_size);
        p.buy_qty = qty;
        p.sell_qty = qty;
        p.buy_avg = leg.buy_avg;
        p.sell_avg = leg.sell_avg;
        p.net_qty = 0;
        view.inputs.push_back(PositionInput{p, contract(leg.strike, leg.type, next_id),
                                            std::nullopt, std::nullopt});
        ++next_id;
    }

    // The library's own analytics: per-leg market IV, Greeks, VaR, stress,
    // and the margin estimate.
    view.risk = compute_portfolio_risk(view.inputs, spot, now_utc_seconds, view.parameters);

    // Margin card: a synthetic capital of Rs 15,00,000, with the library's
    // margin estimate standing in for the utilized figure.
    const MarginEstimate& est = view.risk->margin;
    view.margin = MarginSnapshot{1'500'000.0, std::round(est.total), std::nullopt,
                                 {{"SPAN (model est.)", std::round(est.span)},
                                  {"Exposure (model est.)", std::round(est.exposure)}}};

    const RiskFetchStatus ok{true, std::nullopt, std::uint16_t{200}, std::chrono::milliseconds{18},
                             now_utc_seconds};
    view.positions_status = ok;
    view.margin_status = ok;
    FeedView feed;
    feed.recorder = false;
    feed.connected = true;
    feed.subscribed = legs.size();
    feed.priced = legs.size();
    view.feed = feed;

    const std::string html = render_dashboard_html(view, default_refresh_seconds);
    std::ofstream out{out_path, std::ios::binary | std::ios::trunc};
    out << html;
    out.close();
    if (!out) {
        std::fprintf(stderr, "error: cannot write %s\n", out_path.c_str());
        return 1;
    }
    std::cout << render_dashboard(view);
    std::fprintf(stderr, "wrote %s\n", out_path.c_str());
    return 0;
}
