#include <live_transport/v6_signal.hpp>

#include <algorithm>
#include <cmath>
#include <limits>
#include <sstream>

namespace live_transport::v6 {

namespace {

constexpr double nan = std::numeric_limits<double>::quiet_NaN();
constexpr double year_seconds = 365.0 * 86400.0;
constexpr std::int32_t expiry_close_s = 22'500;  // 15:30 - 09:15

std::int32_t dir_index(std::int32_t dir) noexcept { return dir > 0 ? 0 : 1; }

double ncdf(double x) noexcept { return 0.5 * (1.0 + std::erf(x / std::sqrt(2.0))); }

// Black-Scholes with r = 0; T enters d1 directly, sqrt(T) floored at 1e-6.
double bs_price(double s, double k, double t, double v, bool call) noexcept
{
    v = std::max(v, 1e-4);
    const double sq = std::sqrt(std::max(t, 1e-6));
    const double d1 = (std::log(s / k) + 0.5 * v * v * t) / (v * sq);
    const double d2 = d1 - v * sq;
    return call ? s * ncdf(d1) - k * ncdf(d2) : k * ncdf(-d2) - s * ncdf(-d1);
}

// Implied vol: 40 bisection steps on [0.01, 3.0]; NaN for a non-finite price.
double implied_vol(double px, double s, double k, double t, bool call) noexcept
{
    if (!std::isfinite(px)) {
        return nan;
    }
    double lo = 0.01;
    double hi = 3.0;
    for (int i = 0; i < 40; ++i) {
        const double m = (lo + hi) / 2.0;
        if (bs_price(s, k, t, m, call) > px) {
            hi = m;
        } else {
            lo = m;
        }
    }
    return (lo + hi) / 2.0;
}

// numpy round (half to even) of x / step, times step.
double round_to(double x, std::int32_t step) noexcept { return std::nearbyint(x / step) * step; }

bool parse_hhmm(const std::string& v, std::int64_t& ms) noexcept
{
    if (v.size() != 4 || !std::all_of(v.begin(), v.end(), [](char c) { return c >= '0' && c <= '9'; })) {
        return false;
    }
    const int h = (v[0] - '0') * 10 + (v[1] - '0');
    const int m = (v[2] - '0') * 10 + (v[3] - '0');
    if (h > 23 || m > 59) {
        return false;
    }
    ms = (static_cast<std::int64_t>(h) * 3600 + m * 60) * 1000;
    return true;
}

}  // namespace

std::optional<Config> parse_config(const std::string& text, std::string& error) noexcept
{
    try {
        Config c;
        std::istringstream in(text);
        std::string line;
        bool have_cut = false;
        while (std::getline(in, line)) {
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            if (line.empty() || line[0] == '#') {
                continue;
            }
            std::istringstream ls(line);
            std::string key;
            ls >> key;
            if (key == "pool") {
                std::string name;
                ls >> name;
                const auto it = std::find_if(feature_names.begin(), feature_names.end(),
                                             [&](const char* f) { return name == f; });
                if (it == feature_names.end()) {
                    error = "unknown pool feature " + name;
                    return std::nullopt;
                }
                auto& pool = c.pool[static_cast<std::size_t>(it - feature_names.begin())];
                double x = 0.0;
                while (ls >> x) {
                    pool.push_back(x);
                }
                std::sort(pool.begin(), pool.end());
                continue;
            }
            std::string value;
            ls >> value;
            double num = 0.0;
            const bool is_num = [&] {
                std::istringstream vs(value);
                return static_cast<bool>(vs >> num) && vs.eof();
            }();
            auto as_int = [&](std::int32_t& out) {
                if (!is_num || num != std::floor(num)) {
                    return false;
                }
                out = static_cast<std::int32_t>(num);
                return true;
            };
            bool ok = true;
            if (key == "window_s") ok = as_int(c.window_s);
            else if (key == "points") { ok = is_num; c.points = num; }
            else if (key == "cooldown_s") ok = as_int(c.cooldown_s);
            else if (key == "entry_from") ok = parse_hhmm(value, c.entry_from_ms);
            else if (key == "entry_to") ok = parse_hhmm(value, c.entry_to_ms);
            else if (key == "itm_steps") ok = as_int(c.itm_steps);
            else if (key == "strike_step") ok = as_int(c.strike_step);
            else if (key == "put_lots") ok = as_int(c.put_lots);
            else if (key == "call_lots") ok = as_int(c.call_lots);
            else if (key == "max_losers_per_day") ok = as_int(c.max_losers_per_day);
            else if (key == "oi_window_strikes") ok = as_int(c.oi_window_strikes);
            else if (key == "cut") { ok = is_num; c.cut = num; have_cut = ok; }
            // Exit and order settings belong to the executor; accepted here, checked there.
            else if (key == "exit_time" || key == "lot_size" || key == "stop_pts" || key == "trail_arm_pts" ||
                     key == "trail_pts" || key == "target_pts" || key == "max_hold_s") ok = is_num;
            else {
                error = "unknown key " + key;
                return std::nullopt;
            }
            if (!ok) {
                error = "bad value for " + key + ": " + value;
                return std::nullopt;
            }
        }
        for (std::size_t i = 0; i < feature_count; ++i) {
            if (c.pool[i].empty()) {
                error = std::string("empty pool ") + feature_names[i];
                return std::nullopt;
            }
        }
        if (!have_cut || c.window_s <= 0 || c.points <= 0 || c.strike_step <= 0 || c.put_lots < 0 ||
            c.call_lots < 0 || c.put_lots > 3 || c.call_lots > 3 || c.entry_from_ms >= c.entry_to_ms) {
            error = "config out of range (cut, window, points, strike step, lots 0..3, entry window)";
            return std::nullopt;
        }
        return c;
    } catch (...) {
        error = "config parse failed (allocation)";
        return std::nullopt;
    }
}

bool SignalEngine::init(const Config& config, std::vector<Instrument> universe, std::int32_t dte_days) noexcept
{
    ready_ = false;
    if (universe.empty() || dte_days < 0 || config.window_s <= 0) {
        return false;
    }
    try {
        cfg_ = config;
        universe_ = std::move(universe);
        dte_days_ = dte_days;
        spot_.assign(session_steps, nan);
        s1_.assign(session_seconds, nan);
        iva_.assign(session_seconds, nan);
        oi_.assign(universe_.size() * session_seconds, nan);
        bid_.assign(universe_.size(), nan);
        ask_.assign(universe_.size(), nan);
        oi_now_.assign(universe_.size(), nan);
    } catch (...) {
        return false;
    }
    last_step_ = -1;
    last_second_ = -1;
    have_price_ = false;
    fired_in_step_ = {};
    last_fire_ = {-1'000'000'000, -1'000'000'000};
    busy_ = false;
    losers_ = 0;
    ready_ = true;
    return true;
}

std::int32_t SignalEngine::index_of(std::int32_t strike, bool call) const noexcept
{
    for (std::size_t j = 0; j < universe_.size(); ++j) {
        if (universe_[j].strike == strike && universe_[j].call == call) {
            return static_cast<std::int32_t>(j);
        }
    }
    return -1;
}

std::optional<Signal> SignalEngine::on_option(std::int32_t security_id, std::int64_t ist_ms, double bid,
                                              double ask, double oi) noexcept
{
    if (!ready_) {
        return std::nullopt;
    }
    // Close the seconds that ended before this quote, so the quote counts for its own second only.
    const std::int64_t step = (ist_ms - session_open_ms) / 100;
    std::optional<Signal> out;
    if (step >= 0 && step < session_steps && step > last_step_) {
        out = advance_to(static_cast<std::int32_t>(step), false, 0.0);
    }
    for (std::size_t j = 0; j < universe_.size(); ++j) {
        if (universe_[j].security_id == security_id) {
            if (std::isfinite(bid)) bid_[j] = bid;
            if (std::isfinite(ask)) ask_[j] = ask;
            if (std::isfinite(oi)) oi_now_[j] = oi;
            break;
        }
    }
    return out;
}

std::optional<Signal> SignalEngine::on_index(std::int64_t ist_ms, double price) noexcept
{
    if (!ready_ || !std::isfinite(price) || price <= 0) {
        return std::nullopt;
    }
    const std::int64_t step = (ist_ms - session_open_ms) / 100;
    if (ist_ms < session_open_ms) {
        price_ = price;
        have_price_ = true;
        return std::nullopt;
    }
    if (step >= session_steps) {
        return std::nullopt;
    }
    return advance_to(static_cast<std::int32_t>(step), true, price);
}

std::optional<Signal> SignalEngine::on_timer(std::int64_t ist_ms) noexcept
{
    if (!ready_ || ist_ms < session_open_ms) {
        return std::nullopt;
    }
    const std::int64_t step = std::min<std::int64_t>((ist_ms - session_open_ms) / 100, session_steps - 1);
    if (step <= last_step_) {
        return std::nullopt;
    }
    return advance_to(static_cast<std::int32_t>(step), false, 0.0);
}

// The 30 s condition on the grid: d = spot[k] - spot[k - W] (0 when unknown), up if d >= x, down if <= -x.
bool SignalEngine::cond(std::int32_t step, std::int32_t dir) const noexcept
{
    const std::int32_t lag = cfg_.window_s * 10;
    if (step < lag || step < 0) {
        return false;
    }
    const double d = spot_[static_cast<std::size_t>(step)] - spot_[static_cast<std::size_t>(step - lag)];
    if (!std::isfinite(d)) {
        return false;
    }
    return dir > 0 ? d >= cfg_.points : d <= -cfg_.points;
}

std::optional<Signal> SignalEngine::advance_to(std::int32_t step, bool have_price, double price) noexcept
{
    std::optional<Signal> out;
    if (step > last_step_) {
        // Fill the steps without a tick with the last price and evaluate them as final steps.
        for (std::int32_t k = last_step_ + 1; k < step; ++k) {
            if (k > 0 && k % 10 == 0) {
                close_second(k / 10 - 1);
            }
            spot_[static_cast<std::size_t>(k)] = have_price_ ? price_ : nan;
            fired_in_step_ = {};
            if (auto s = evaluate(k); s && !out) {
                out = s;
            }
        }
        if (step > 0 && step % 10 == 0) {
            close_second(step / 10 - 1);
        }
        last_step_ = step;
        fired_in_step_ = {};
    }
    if (have_price) {
        price_ = price;
        have_price_ = true;
    }
    spot_[static_cast<std::size_t>(step)] = have_price_ ? price_ : nan;
    if (auto s = evaluate(step); s && !out) {
        out = s;
    }
    return out;
}

std::optional<Signal> SignalEngine::evaluate(std::int32_t step) noexcept
{
    const std::int32_t e0 = static_cast<std::int32_t>((cfg_.entry_from_ms - session_open_ms) / 100);
    const std::int32_t e1 = static_cast<std::int32_t>((cfg_.entry_to_ms - session_open_ms) / 100);
    std::optional<Signal> out;
    for (const std::int32_t dir : {1, -1}) {
        const std::int32_t di = dir_index(dir);
        if (fired_in_step_[di] || !cond(step, dir) || cond(step - 1, dir)) {
            continue;
        }
        if (step < e0 || step > e1 || step - last_fire_[di] < cfg_.cooldown_s * 10) {
            continue;
        }
        fired_in_step_[di] = true;
        last_fire_[di] = step;
        if (!out) {
            out = make_signal(step, dir);
        }
    }
    return out;
}

void SignalEngine::close_second(std::int32_t second) noexcept
{
    if (second < 0 || second >= session_seconds || second <= last_second_) {
        return;
    }
    for (std::int32_t s = last_second_ + 1; s <= second; ++s) {
        const auto us = static_cast<std::size_t>(s);
        s1_[us] = spot_[static_cast<std::size_t>(s * 10 + 9 < session_steps ? s * 10 + 9 : session_steps - 1)];
        if (!std::isfinite(s1_[us])) {
            s1_[us] = have_price_ ? price_ : nan;
        }
        for (std::size_t j = 0; j < universe_.size(); ++j) {
            oi_[j * session_seconds + us] = oi_now_[j];
        }
        const double iv = std::isfinite(s1_[us]) ? atm_iv(s, s1_[us]) : nan;
        iva_[us] = std::isfinite(iv) ? iv : (s > 0 ? iva_[us - 1] : nan);
    }
    last_second_ = second;
}

double SignalEngine::atm_iv(std::int32_t second, double spot) const noexcept
{
    const auto k = static_cast<std::int32_t>(round_to(spot, cfg_.strike_step));
    const double t = (static_cast<double>(dte_days_) * 86400.0 + expiry_close_s - second) / year_seconds;
    double sum = 0.0;
    for (const bool call : {true, false}) {
        const std::int32_t j = index_of(k, call);
        if (j < 0) {
            return nan;
        }
        const double mid = (bid_[static_cast<std::size_t>(j)] + ask_[static_cast<std::size_t>(j)]) / 2.0;
        sum += implied_vol(mid, spot, k, t, call);
    }
    return sum / 2.0;
}

double SignalEngine::score(const Features& f) const noexcept
{
    double s = 0.0;
    for (std::size_t i = 0; i < feature_count; ++i) {
        const auto& r = cfg_.pool[i];
        const std::size_t n = r.size();
        const double median = n % 2 ? r[n / 2] : (r[n / 2 - 1] + r[n / 2]) / 2.0;
        const double v = std::isnan(f.v[i]) ? median : f.v[i];
        s += static_cast<double>(std::upper_bound(r.begin(), r.end(), v) - r.begin()) / static_cast<double>(n);
    }
    return s / static_cast<double>(feature_count);
}

Signal SignalEngine::make_signal(std::int32_t step, std::int32_t dir) noexcept
{
    Signal sg;
    sg.step = step;
    sg.dir = dir;
    const std::int32_t t = step / 10;
    const double s = price_;
    sg.spot = s;
    const auto atm = static_cast<std::int32_t>(round_to(s, cfg_.strike_step));
    sg.strike = dir > 0 ? atm - cfg_.strike_step * cfg_.itm_steps : atm + cfg_.strike_step * cfg_.itm_steps;
    const std::int32_t trade_j = index_of(sg.strike, dir > 0);
    sg.security_id = trade_j >= 0 ? universe_[static_cast<std::size_t>(trade_j)].security_id : 0;

    // Value at second max(t - lag, 0) of a per-second series; the current value if that second is still open.
    auto at = [&](const double* row, std::int32_t lag, double now) {
        const std::int32_t i = std::max(t - lag, 0);
        return i <= last_second_ ? row[i] : now;
    };
    // OI near the money: ATM +/- 2 strikes, both types. Now = current quotes.
    double c_now = 0, p_now = 0, c5 = 0, p5 = 0, c15 = 0, p15 = 0, c_then = 0, p_then = 0;
    auto add = [](double& acc, double x) { if (!std::isnan(x)) acc += x; };  // numpy nansum
    for (std::int32_t i = -cfg_.oi_window_strikes; i <= cfg_.oi_window_strikes; ++i) {
        for (const bool call : {true, false}) {
            const std::int32_t j = index_of(atm + cfg_.strike_step * i, call);
            if (j < 0) {
                continue;
            }
            const double* row = &oi_[static_cast<std::size_t>(j) * session_seconds];
            const double now = oi_now_[static_cast<std::size_t>(j)];
            const double o15 = at(row, 900, now);
            add(call ? c_now : p_now, now);
            add(call ? c5 : p5, now - at(row, 300, now));
            add(call ? c15 : p15, now - o15);
            add(call ? c_then : p_then, o15);
        }
    }
    const double tot = c_now + p_now;
    sg.features.v[static_cast<std::size_t>(Feature::OI_FLOW5)] = dir * (p5 - c5) / tot;
    sg.features.v[static_cast<std::size_t>(Feature::OI_FLOW15)] = dir * (p15 - c15) / tot;
    const double pcr_now = p_now / std::max(c_now, 1.0);
    const double pcr_then = p_then / std::max(c_then, 1.0);
    sg.features.v[static_cast<std::size_t>(Feature::PCR_CHG15)] = dir * (pcr_now - pcr_then);
    // Trend over 15 min and ATM IV change over 60 s (IV not signed by direction).
    sg.features.v[static_cast<std::size_t>(Feature::TREND15)] = dir * (s - at(s1_.data(), 900, s));
    double iv_now = atm_iv(t, s);
    if (!std::isfinite(iv_now) && last_second_ >= 0) {
        iv_now = iva_[static_cast<std::size_t>(last_second_)];
    }
    sg.features.v[static_cast<std::size_t>(Feature::IV_CHG60)] = iv_now - at(iva_.data(), 60, iv_now);

    sg.score = score(sg.features);
    sg.confident = sg.score >= cfg_.cut;
    sg.lots = dir < 0 ? cfg_.put_lots : cfg_.call_lots;
    sg.take = sg.confident && sg.security_id != 0 && sg.lots > 0 && !busy_ && losers_ < cfg_.max_losers_per_day;
    return sg;
}

void SignalEngine::on_trade_closed(double pnl_rupees) noexcept
{
    busy_ = false;
    if (pnl_rupees <= 0) {
        ++losers_;
    }
}

}  // namespace live_transport::v6
