#include <live_transport/trending_fly.hpp>

#include <algorithm>
#include <limits>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace live_transport {

using std::chrono::milliseconds;
using trading_platform::adapters::HttpHeader;
using trading_platform::adapters::HttpMethod;
using trading_platform::adapters::HttpRequest;
using trading_platform::adapters::HttpResponse;
using trading_platform::adapters::HttpResult;
using trading_platform::adapters::HttpTransportPort;
using trading_platform::adapters::TransportFailure;

namespace {

constexpr std::uint16_t http_ok = 200;
constexpr std::string_view operation_session = "trend_session";
constexpr std::string_view operation_place = "trend_place";
constexpr std::string_view operation_book = "trend_book";
constexpr std::string_view operation_cancel = "trend_cancel";

void append_field(std::string& out, std::string_view name, std::string_view value)
{
    out.push_back(' ');
    out.append(name);
    out.push_back('=');
    out.append(value);
}

void append_field(std::string& out, std::string_view name, std::uint64_t value)
{
    append_field(out, name, std::string_view{std::to_string(value)});
}

void append_signed(std::string& out, std::string_view name, std::int64_t value)
{
    append_field(out, name, std::string_view{std::to_string(value)});
}

void wipe_response(HttpResult& result) noexcept
{
    if (!result.has_response()) {
        return;
    }
    auto& response = const_cast<HttpResponse&>(result.response());
    secure_wipe(response.body);
    for (HttpHeader& header : response.headers) {
        secure_wipe(header.value);
    }
}

bool is_final(CanaryOrderState s) noexcept
{
    return s == CanaryOrderState::FILLED || s == CanaryOrderState::CANCELLED ||
           s == CanaryOrderState::REJECTED;
}

constexpr std::size_t leg_index(CondorLegRole role) noexcept
{
    return static_cast<std::size_t>(role);
}

constexpr bool is_short(std::size_t leg) noexcept
{
    return leg == leg_index(CondorLegRole::SHORT_CE) || leg == leg_index(CondorLegRole::SHORT_PE);
}

// (a - b) x qty in paise, signed.
std::int64_t signed_value(std::uint64_t a, std::uint64_t b, std::uint64_t qty) noexcept
{
    return (static_cast<std::int64_t>(a) - static_cast<std::int64_t>(b)) *
           static_cast<std::int64_t>(qty);
}

std::variant<std::string, MasterFileError> read_with_retry(CondorEnvironment& environment,
                                                           std::string_view path)
{
    std::variant<std::string, MasterFileError> content = MasterFileError::READ_FAILED;
    for (std::uint32_t attempt = 0; attempt < condor_file_read_attempts; ++attempt) {
        content = environment.read_file(path);
        if (std::holds_alternative<std::string>(content)) {
            return content;
        }
        environment.clock().sleep_for(condor_file_retry_pause);
    }
    return content;
}

}  // namespace

// ---------------------------------------------------------------------------
// Pure functions
// ---------------------------------------------------------------------------

std::string_view to_string(TrendMode v) noexcept
{
    switch (v) {
    case TrendMode::DOWN:
        return "DOWN";
    case TrendMode::UP:
        return "UP";
    }
    return "INVALID";
}

std::array<std::uint64_t, condor_leg_count> trend_leg_quantities(TrendMode mode) noexcept
{
    const std::uint64_t ce_lots = mode == TrendMode::DOWN ? trend_heavy_lots : trend_light_lots;
    const std::uint64_t pe_lots = mode == TrendMode::DOWN ? trend_light_lots : trend_heavy_lots;
    std::array<std::uint64_t, condor_leg_count> q{};
    q[leg_index(CondorLegRole::HEDGE_CE)] = ce_lots * condor_lot_size;
    q[leg_index(CondorLegRole::SHORT_CE)] = ce_lots * condor_lot_size;
    q[leg_index(CondorLegRole::HEDGE_PE)] = pe_lots * condor_lot_size;
    q[leg_index(CondorLegRole::SHORT_PE)] = pe_lots * condor_lot_size;
    return q;
}

std::optional<std::int64_t>
trend_mark_to_market(std::span<const CondorLeg> legs,
                     std::span<const std::optional<std::uint64_t>> ltps,
                     std::int64_t realised) noexcept
{
    if (legs.size() != ltps.size()) {
        return std::nullopt;
    }
    std::int64_t total = realised;
    for (std::size_t i = 0; i < legs.size(); ++i) {
        const CondorLeg& l = legs[i];
        if (l.open_qty == 0) {
            continue;
        }
        const bool sold = l.role == CondorLegRole::SHORT_CE || l.role == CondorLegRole::SHORT_PE;
        if (sold) {
            if (!ltps[i]) {
                return std::nullopt;
            }
            total += signed_value(l.entry_paise, *ltps[i], l.open_qty);
        } else {
            total += signed_value(ltps[i].value_or(0), l.entry_paise, l.open_qty);
        }
    }
    return total;
}

std::uint64_t trend_stop_paise(std::uint64_t fill_paise, std::uint64_t mult_x100) noexcept
{
    if (mult_x100 == 0) {
        return 0;
    }
    if (mult_x100 == trend_default_side_stop_mult) {
        return condor_stop_paise(fill_paise);  // The original rule, unchanged.
    }
    return (fill_paise * mult_x100 + 50) / 100;
}

// ---------------------------------------------------------------------------
// Command line
// ---------------------------------------------------------------------------

std::variant<TrendOptions, DrillArgFailure>
parse_trend_arguments(std::span<const std::string_view> args) noexcept
{
    try {
        TrendOptions o;
        bool execute = false;
        bool target_seen = false;
        bool shift_seen = false;
        bool strangle_seen = false;
        bool stop_mult_seen = false;
        bool rank_seen = false;
        bool pe_shift_seen = false;
        std::vector<std::string_view> forwarded;
        std::vector<std::size_t> origin;  // forwarded index -> args index
        for (std::size_t i = 0; i < args.size(); ++i) {
            const std::string_view arg = args[i];
            const std::size_t eq = arg.find('=');
            const std::string_view name = arg.substr(0, eq);
            const std::string_view value =
                eq == std::string_view::npos ? std::string_view{} : arg.substr(eq + 1);
            if (name == flag_execute_condor) {
                return DrillArgFailure{DrillArgError::UNKNOWN_ARGUMENT, i, {}};
            }
            if (name == flag_execute_trend) {
                if (eq != std::string_view::npos) {
                    return DrillArgFailure{DrillArgError::MALFORMED, i, flag_execute_trend};
                }
                if (execute) {
                    return DrillArgFailure{DrillArgError::DUPLICATE, i, flag_execute_trend};
                }
                execute = true;
                continue;
            }
            if (name == flag_mode) {
                if (o.mode) {
                    return DrillArgFailure{DrillArgError::DUPLICATE, i, flag_mode};
                }
                if (value == "DOWN") {
                    o.mode = TrendMode::DOWN;
                } else if (value == "UP") {
                    o.mode = TrendMode::UP;
                } else {
                    return DrillArgFailure{DrillArgError::INVALID_VALUE, i, flag_mode};
                }
                continue;
            }
            if (name == flag_ce_lots || name == flag_pe_lots) {
                const std::string_view flag = name == flag_ce_lots ? flag_ce_lots : flag_pe_lots;
                std::optional<std::uint64_t>& out = name == flag_ce_lots ? o.ce_lots : o.pe_lots;
                if (out) {
                    return DrillArgFailure{DrillArgError::DUPLICATE, i, flag};
                }
                if (eq == std::string_view::npos || value.size() != 1 || value[0] < '1' ||
                    static_cast<std::uint64_t>(value[0] - '0') > trend_max_side_lots) {
                    return DrillArgFailure{DrillArgError::INVALID_VALUE, i, flag};
                }
                out = static_cast<std::uint64_t>(value[0] - '0');
                continue;
            }
            if (name == flag_short_shift) {
                if (shift_seen) {
                    return DrillArgFailure{DrillArgError::DUPLICATE, i, flag_short_shift};
                }
                shift_seen = true;
                std::string_view digits = value;
                const bool negative = !digits.empty() && digits[0] == '-';
                if (!digits.empty() && (digits[0] == '-' || digits[0] == '+')) {
                    digits.remove_prefix(1);
                }
                if (eq == std::string_view::npos || digits.size() != 1 || digits[0] < '0' ||
                    static_cast<std::int64_t>(digits[0] - '0') > trend_max_short_shift) {
                    return DrillArgFailure{DrillArgError::INVALID_VALUE, i, flag_short_shift};
                }
                const auto steps = static_cast<std::int64_t>(digits[0] - '0');
                o.short_shift_steps = negative ? -steps : steps;
                continue;
            }
            if (name == flag_pe_shift) {
                if (pe_shift_seen) {
                    return DrillArgFailure{DrillArgError::DUPLICATE, i, flag_pe_shift};
                }
                pe_shift_seen = true;
                std::string_view digits = value;
                const bool negative = !digits.empty() && digits[0] == '-';
                if (!digits.empty() && (digits[0] == '-' || digits[0] == '+')) {
                    digits.remove_prefix(1);
                }
                if (eq == std::string_view::npos || digits.size() != 1 || digits[0] < '0' ||
                    static_cast<std::int64_t>(digits[0] - '0') > trend_max_pe_shift) {
                    return DrillArgFailure{DrillArgError::INVALID_VALUE, i, flag_pe_shift};
                }
                const auto steps = static_cast<std::int64_t>(digits[0] - '0');
                o.pe_shift_steps = negative ? -steps : steps;
                continue;
            }
            if (name == flag_strangle_steps) {
                if (strangle_seen) {
                    return DrillArgFailure{DrillArgError::DUPLICATE, i, flag_strangle_steps};
                }
                strangle_seen = true;
                if (eq == std::string_view::npos || value.size() != 1 || value[0] < '0' ||
                    static_cast<std::int64_t>(value[0] - '0') > trend_max_strangle_steps) {
                    return DrillArgFailure{DrillArgError::INVALID_VALUE, i, flag_strangle_steps};
                }
                o.strangle_steps = static_cast<std::int64_t>(value[0] - '0');
                continue;
            }
            if (name == flag_profit_target) {
                if (target_seen) {
                    return DrillArgFailure{DrillArgError::DUPLICATE, i, flag_profit_target};
                }
                target_seen = true;
                // LIVE-TR-017: 0 means no profit target.
                const auto paise = parse_rupees_paise(value);
                if (eq == std::string_view::npos || !paise ||
                    *paise > trend_max_profit_target_paise) {
                    return DrillArgFailure{DrillArgError::INVALID_VALUE, i, flag_profit_target};
                }
                o.profit_target_paise = *paise;
                continue;
            }
            if (name == flag_side_stop_mult) {
                if (stop_mult_seen) {
                    return DrillArgFailure{DrillArgError::DUPLICATE, i, flag_side_stop_mult};
                }
                stop_mult_seen = true;
                // parse_rupees_paise reads "1.5" as 150: the multiplier x 100.
                const auto mult = parse_rupees_paise(value);
                if (eq == std::string_view::npos || !mult ||
                    (*mult != 0 && (*mult < trend_min_side_stop_mult ||
                                    *mult > trend_max_side_stop_mult))) {
                    return DrillArgFailure{DrillArgError::INVALID_VALUE, i, flag_side_stop_mult};
                }
                o.side_stop_mult = *mult;
                continue;
            }
            if (name == flag_atm_strike) {
                if (o.atm_strike_paise) {
                    return DrillArgFailure{DrillArgError::DUPLICATE, i, flag_atm_strike};
                }
                std::uint64_t points = 0;
                bool digits = eq != std::string_view::npos && !value.empty() && value.size() <= 6;
                for (const char c : value) {
                    digits = digits && c >= '0' && c <= '9';
                    points = digits ? points * 10 + static_cast<std::uint64_t>(c - '0') : 0;
                }
                const std::uint64_t paise = points * 100;
                if (!digits || points == 0 || paise % condor_strike_step_paise != 0) {
                    return DrillArgFailure{DrillArgError::INVALID_VALUE, i, flag_atm_strike};
                }
                o.atm_strike_paise = paise;
                continue;
            }
            if (name == flag_adopt_state) {
                if (o.adopt_state) {
                    return DrillArgFailure{DrillArgError::DUPLICATE, i, flag_adopt_state};
                }
                if (eq == std::string_view::npos || value.empty()) {
                    return DrillArgFailure{DrillArgError::INVALID_VALUE, i, flag_adopt_state};
                }
                o.adopt_state = std::string{value};
                continue;
            }
            if (name == flag_trend_expiry_rank) {
                if (rank_seen) {
                    return DrillArgFailure{DrillArgError::DUPLICATE, i, flag_trend_expiry_rank};
                }
                rank_seen = true;
                if (eq == std::string_view::npos || value.size() != 1 || value[0] < '0' ||
                    static_cast<std::uint64_t>(value[0] - '0') > trend_max_expiry_rank) {
                    return DrillArgFailure{DrillArgError::INVALID_VALUE, i, flag_trend_expiry_rank};
                }
                o.expiry_rank = static_cast<std::uint64_t>(value[0] - '0');
                continue;
            }
            forwarded.push_back(arg);
            origin.push_back(i);
        }
        if (execute) {
            forwarded.push_back(flag_execute_condor);
            origin.push_back(args.size());
        }
        auto parsed = parse_condor_arguments(forwarded);
        if (auto* f = std::get_if<DrillArgFailure>(&parsed)) {
            DrillArgFailure failure = *f;
            failure.argument =
                failure.argument < origin.size() ? origin[failure.argument] : args.size();
            if (failure.flag == flag_execute_condor) {
                failure.flag = flag_execute_trend;
            }
            return failure;
        }
        o.base = std::get<CondorOptions>(std::move(parsed));
        if (!o.mode) {
            return DrillArgFailure{DrillArgError::INCOMPLETE, args.size(), flag_mode};
        }
        if (o.ce_lots.has_value() != o.pe_lots.has_value()) {
            return DrillArgFailure{DrillArgError::INCOMPLETE, args.size(),
                                   o.ce_lots ? flag_pe_lots : flag_ce_lots};
        }
        return o;
    } catch (...) {
        return DrillArgFailure{DrillArgError::OUT_OF_MEMORY, args.size(), {}};
    }
}

std::string_view trend_usage() noexcept
{
    return "usage: live_trending_fly --mode=DOWN|UP (--dry-run | --execute-trend --auth-id=<id> "
           "--rest-base-uri=<https uri> --session-path=<p> --orders-path=<p> --place-path=<p> "
           "--cancel-path=<p>) --tick-size=<rupees> --dhan-master=<file> --xts-master=<file> "
           "--spot-file=<health.json> --ltp-file=<ltp_snapshot.json> --state-file=<file> "
           "[--profit-target=<rupees, default 9000; 0 = none>] "
           "[--ce-lots=<1..9> --pe-lots=<1..9>] [--expiry-rank=<0 nearest (default) | 1 next>] [--pe-shift-steps=<-3..3>] [--short-shift-steps=<-3..3>] [--strangle-steps=<0..3>] "
           "[--adopt-state=<released state file: take back its OPEN legs, no entry>] "
           "[--side-stop-mult=<0 | 1.1..5.0, default 2.0; 0 = no per-side stop>] "
           "[--atm-strike=<points, within 100 of the engine's ATM>] "
           "[--hedge-ce-strike=<points>] [--hedge-pe-strike=<points>] "
           "[--hedge-distance=<points, default 1000>] [--hedge-max-price=<rupees, default 5.00>] "
           "[--exit-time=<HH:MM, default 15:00>] [--stale-limit-s=<s, default 60>] "
           "[--short-reprice-tries=<0..5, default 3>] [--short-max-slip=<rupees 0..20, default 3.00>] "
           "[--LT_RUN_KILL_FILE=<path>] "
           "[--LT_STRATEGY_UNCERTAIN_RESOLVE_MS=<5000..60000, default 20000>] "
           "[--LT_KEY=value ...]";
}

// ---------------------------------------------------------------------------
// Run
// ---------------------------------------------------------------------------

struct TrendPlan {
    CondorPlan base;
    TrendMode mode{TrendMode::DOWN};
    std::array<std::uint64_t, condor_leg_count> quantity{};
    std::uint64_t profit_target_paise{0};  // 0: no target.
    std::uint64_t side_stop_mult{trend_default_side_stop_mult};  // x100; 0: no per-side stop.
    std::string run_kill_file;  // LT_RUN_KILL_FILE; empty: none.
    // LIVE-TR-025 --adopt-state: base.legs already hold the released run's open quantities and entry prices.
    bool adopt{false};
};

// The state of one run. In namespace live_transport (not an anonymous one)
// because CredentialAccess names it as a friend.
class TrendingFlyRun {
  public:
    TrendingFlyRun(const TrendPlan& plan, HttpTransportPort& rest,
                   const DrillRestCredentials& credentials, CondorEnvironment& environment)
        : plan_{plan.base}, quantity_{plan.quantity}, target_{plan.profit_target_paise},
          stop_mult_{plan.side_stop_mult}, run_kill_file_{plan.run_kill_file}, adopt_{plan.adopt}, rest_{rest},
          credentials_{credentials}, env_{environment}, clock_{environment.clock()},
          legs_{plan.base.legs}, order_plan_{plan.base.orders}
    {
    }

    CondorOutcome run();
    [[nodiscard]] std::int64_t realised() const noexcept { return realised_; }

  private:
    struct OrderSpec {
        std::size_t leg;
        bool buy;
        std::uint64_t quantity;
        std::uint64_t limit_paise;
    };

    // NOT_PLACED (LIVE-TR-017): an UNCERTAIN send whose tag stayed absent from
    // the book through the resolve window on enough good reads.
    enum class Placed : std::uint8_t { OK, REFUSED, NOT_SENT, UNCERTAIN, NOT_PLACED };

    struct Execution {
        std::string tag;
        Placed placed{Placed::NOT_SENT};
        std::optional<CanaryOrderId> order_id;
        std::optional<CanaryBookEntry> entry;
        std::optional<std::uint64_t> average_paise;
        bool cancel_sent{false};
        bool certain{true};
        std::uint64_t filled{0};
        std::uint32_t good_reads{0};  // Book reads that parsed this order's tag.
    };

    bool login();
    HttpResult send(HttpRequest& request);
    std::optional<std::string> next_tag();
    Execution place(const OrderSpec& spec);
    bool read_book(std::vector<Execution>& executions);
    static bool settled(const Execution& e, const OrderSpec& spec);
    void cancel(Execution& e);
    void resolve_uncertain(std::span<const OrderSpec> specs, std::vector<Execution>& executions);
    std::vector<Execution> execute(std::span<const OrderSpec> specs, milliseconds window);

    bool refresh_quotes();
    bool refresh_quotes_from(const std::string& file);
    std::optional<std::uint64_t> ltp(std::size_t leg) const;

    bool enter();
    bool sell_shorts();
    bool buy_back(std::size_t leg);
    bool sell_hedge(std::size_t leg);
    bool close_side(bool call_side);
    bool close_all();
    bool hold();

    [[nodiscard]] bool flat() const noexcept;
    void persist(CondorPhase phase);
    void log(std::string line);
    void log_leg_event(std::string_view event, std::size_t leg);

    const CondorPlan& plan_;
    const std::array<std::uint64_t, condor_leg_count> quantity_;
    const std::uint64_t target_;
    const std::uint64_t stop_mult_;
    const std::string run_kill_file_;
    const bool adopt_;
    HttpTransportPort& rest_;
    const DrillRestCredentials& credentials_;
    CondorEnvironment& env_;
    DrillClock& clock_;
    std::array<CondorLeg, condor_leg_count> legs_;
    StrategyPlan order_plan_;
    std::optional<Credential> token_;
    std::array<std::optional<std::uint64_t>, condor_leg_count> ltp_{};
    std::chrono::steady_clock::time_point last_fresh_{};
    bool on_backup_{false};      // Quotes now come from the backup file.
    bool stale_alerted_{false};  // FEED_STALE alert logged, not yet restored.
    std::uint64_t tag_counter_{0};
    std::int64_t realised_{0};
    CondorOutcome outcome_{CondorOutcome::FAIL};
};

void TrendingFlyRun::log(std::string line)
{
    env_.out(line);
}

void TrendingFlyRun::log_leg_event(std::string_view event, std::size_t leg)
{
    std::string line = "trend";
    append_field(line, "event", event);
    append_field(line, "leg", to_string(legs_[leg].role));
    append_field(line, "open_qty", legs_[leg].open_qty);
    log(std::move(line));
}

void TrendingFlyRun::persist(CondorPhase phase)
{
    try {
        const std::string text = render_condor_state(phase, legs_, env_.utc_now_ns());
        if (!env_.write_file_atomic(plan_.state_file, text)) {
            env_.err("trend state_error=WRITE_FAILED");
        }
    } catch (...) {
        env_.err("trend state_error=OUT_OF_MEMORY");
    }
}

bool TrendingFlyRun::flat() const noexcept
{
    return std::all_of(legs_.begin(), legs_.end(),
                       [](const CondorLeg& l) { return l.open_qty == 0; });
}

HttpResult TrendingFlyRun::send(HttpRequest& request)
{
    try {
        HttpHeader& header = request.headers.emplace_back();
        header.name = plan_.orders.session_vocabulary.auth_header;
        const std::string_view value = CredentialAccess::view(*token_);
        header.value.reserve(value.size());
        header.value.append(value);
    } catch (...) {
        for (HttpHeader& header : request.headers) {
            secure_wipe(header.value);
        }
        return TransportFailure::NOT_SENT;
    }
    HttpResult result = rest_.send(request);
    for (HttpHeader& header : request.headers) {
        secure_wipe(header.value);
    }
    return result;
}

bool TrendingFlyRun::login()
{
    HttpRequest request{
        std::string{operation_session}, HttpMethod::POST, plan_.orders.session_target, {}, {}};
    std::optional<SecretString> body =
        HandshakeDrill::compose_session_body(plan_.orders.session_vocabulary, credentials_);
    if (!body) {
        log("trend step=SESSION result=FAIL error=REQUEST_COMPOSITION_FAILED");
        return false;
    }
    request.headers.push_back(HttpHeader{"Content-Type", "application/json"});
    request.body.reserve(body->view().size());
    request.body.append(body->view());
    HttpResult result = rest_.send(request);
    secure_wipe(request.body);
    std::string line = "trend step=SESSION";
    if (!result.has_response()) {
        append_field(line, "result", "FAIL");
        append_field(line, "error", to_string(result.failure()));
    } else {
        append_field(line, "http_status", static_cast<std::uint64_t>(result.response().status));
        if (result.response().status != http_ok) {
            append_field(line, "result", "FAIL");
        } else {
            auto taken = json_take_credential(result.response().body,
                                              plan_.orders.session_vocabulary.token_path);
            if (const auto* e = std::get_if<JsonPathError>(&taken)) {
                append_field(line, "result", "FAIL");
                append_field(line, "error", to_string(*e));
            } else {
                token_.emplace(std::get<Credential>(std::move(taken)));
                append_field(line, "result", "PASS");
            }
        }
    }
    wipe_response(result);
    log(std::move(line));
    return token_.has_value();
}

std::optional<std::string> TrendingFlyRun::next_tag()
{
    return make_canary_tag(plan_.orders.vocabulary.order.tag_prefix,
                           plan_.tag_seed + tag_counter_++);
}

TrendingFlyRun::Execution TrendingFlyRun::place(const OrderSpec& spec)
{
    Execution e;
    const CanaryVocabulary& v = plan_.orders.vocabulary.order;
    std::string line = "trend event=PLACE";
    append_field(line, "leg", to_string(legs_[spec.leg].role));
    append_field(line, "side", spec.buy ? "BUY" : "SELL");
    append_field(line, "qty", spec.quantity);
    append_field(line, "limit_paise", spec.limit_paise);

    std::optional<std::string> tag = next_tag();
    std::optional<std::string> body;
    if (tag) {
        e.tag = std::move(*tag);
        order_plan_.instrument.xts_instrument_id = legs_[spec.leg].instrument.xts_instrument_id;
        body = StrategyDrill::compose_place_body(
            order_plan_, spec.buy ? std::string_view{v.side_buy_value}
                                  : std::string_view{plan_.orders.vocabulary.side_sell_value},
            spec.quantity, spec.limit_paise, e.tag);
    }
    if (!body) {
        e.placed = Placed::NOT_SENT;
        append_field(line, "result", "NOT_SENT");
        log(std::move(line));
        return e;
    }
    HttpRequest request{std::string{operation_place},
                        HttpMethod::POST,
                        plan_.orders.place_target,
                        {HttpHeader{"Content-Type", "application/json"}},
                        std::move(*body)};
    HttpResult result = send(request);
    if (!result.has_response()) {
        e.placed = result.failure() == TransportFailure::NOT_SENT ? Placed::NOT_SENT
                                                                    : Placed::UNCERTAIN;
    } else {
        const std::uint16_t status = result.response().status;
        append_field(line, "http_status", static_cast<std::uint64_t>(status));
        if (status == http_ok) {
            auto id = read_canary_order_id(result.response().body, v);
            if (std::holds_alternative<JsonPathError>(id)) {
                e.placed = Placed::UNCERTAIN;
            } else {
                e.order_id = std::get<CanaryOrderId>(std::move(id));
                e.placed = Placed::OK;
            }
        } else {
            e.placed = status >= 400 && status < 500 ? Placed::REFUSED : Placed::UNCERTAIN;
        }
    }
    wipe_response(result);
    append_field(line, "result",
                 e.placed == Placed::OK        ? "OK"
                 : e.placed == Placed::REFUSED ? "REFUSED"
                 : e.placed == Placed::NOT_SENT ? "NOT_SENT"
                                                : "UNCERTAIN");
    log(std::move(line));
    return e;
}

bool TrendingFlyRun::read_book(std::vector<Execution>& executions)
{
    HttpRequest request{
        std::string{operation_book}, HttpMethod::GET, plan_.orders.orders_target, {}, {}};
    HttpResult result = send(request);
    bool ok = result.has_response() && result.response().status == http_ok;
    if (!ok) {
        // LIVE-TR-017: a failed read changes nothing; the last good read stands.
        std::string line = "trend event=BOOK_READ result=FAIL";
        if (result.has_response()) {
            append_field(line, "http_status", static_cast<std::uint64_t>(result.response().status));
        } else {
            append_field(line, "error", to_string(result.failure()));
        }
        log(std::move(line));
    }
    if (ok) {
        const std::string_view body = result.response().body;
        const auto& path = plan_.orders.session_vocabulary.orders_array_path;
        const CanaryVocabulary& v = plan_.orders.vocabulary.order;
        const std::string fields[] = {v.book_tag_field, plan_.price_field};
        auto rows = read_json_object_rows(body, path, fields);
        for (Execution& e : executions) {
            if (e.placed == Placed::NOT_SENT || e.placed == Placed::NOT_PLACED) {
                continue;
            }
            auto read = read_canary_book(body, path, v, e.tag);
            if (std::holds_alternative<JsonPathError>(read)) {
                ok = false;
                continue;
            }
            ++e.good_reads;
            CanaryBookEntry entry = std::get<CanaryBookEntry>(std::move(read));
            if (entry.order_id) {
                if (!e.order_id) {
                    e.order_id = entry.order_id;
                } else if (e.order_id->text != entry.order_id->text) {
                    entry.state = CanaryOrderState::AMBIGUOUS;
                }
            }
            e.entry = std::move(entry);
            if (const auto* table = std::get_if<0>(&rows)) {
                for (const auto& row : *table) {
                    if (row[0] && *row[0] == e.tag && row[1]) {
                        e.average_paise = parse_rupees_paise(*row[1]);
                    }
                }
            }
        }
    }
    wipe_response(result);
    return ok;
}

bool TrendingFlyRun::settled(const Execution& e, const OrderSpec& spec)
{
    if (e.placed == Placed::NOT_SENT || e.placed == Placed::NOT_PLACED) {
        return true;
    }
    if (!e.entry) {
        return false;
    }
    const CanaryOrderState s = e.entry->state;
    if (s == CanaryOrderState::AMBIGUOUS || e.entry->filled >= spec.quantity || is_final(s)) {
        return true;
    }
    return e.placed == Placed::REFUSED && s == CanaryOrderState::ABSENT;
}

void TrendingFlyRun::cancel(Execution& e)
{
    if (!e.order_id) {
        return;
    }
    auto composed = StrategyDrill::compose_cancel(order_plan_, *e.order_id, e.tag);
    if (!composed) {
        return;
    }
    const HttpMethod method = plan_.orders.vocabulary.order.cancel_method;
    HttpRequest request{std::string{operation_cancel}, method, std::move(composed->first), {},
                        std::move(composed->second)};
    if (!request.body.empty()) {
        request.headers.push_back(HttpHeader{"Content-Type", "application/json"});
    }
    HttpResult result = send(request);
    e.cancel_sent = true;
    std::string line = "trend event=CANCEL";
    if (result.has_response()) {
        append_field(line, "http_status", static_cast<std::uint64_t>(result.response().status));
    } else {
        append_field(line, "error", to_string(result.failure()));
    }
    wipe_response(result);
    log(std::move(line));
}

std::vector<TrendingFlyRun::Execution> TrendingFlyRun::execute(std::span<const OrderSpec> specs,
                                                               milliseconds window)
{
    std::vector<Execution> executions;
    executions.reserve(specs.size());
    for (const OrderSpec& spec : specs) {
        executions.push_back(place(spec));
    }
    const milliseconds poll = plan_.orders.vocabulary.order.poll_interval;
    const auto all_settled = [&] {
        for (std::size_t i = 0; i < specs.size(); ++i) {
            if (!settled(executions[i], specs[i])) {
                return false;
            }
        }
        return true;
    };
    const auto poll_until = [&](milliseconds limit) {
        const auto deadline = clock_.now() + limit;
        std::uint32_t retries = 0;
        for (;;) {
            const bool read_ok = read_book(executions);
            if (all_settled()) {
                return;
            }
            const auto now = clock_.now();
            if (now >= deadline) {
                // LIVE-TR-017: the decision at the window's end rests on a good
                // read; a failed last read is read again (bounded).
                if (read_ok || retries >= condor_book_deadline_retries) {
                    return;
                }
                ++retries;
                continue;
            }
            const auto remaining = std::chrono::duration_cast<milliseconds>(deadline - now);
            clock_.sleep_for(std::clamp(remaining, milliseconds{1}, poll));
        }
    };
    poll_until(window);
    resolve_uncertain(specs, executions);

    bool cancelled = false;
    for (std::size_t i = 0; i < specs.size(); ++i) {
        if (!settled(executions[i], specs[i])) {
            cancel(executions[i]);
            cancelled = cancelled || executions[i].cancel_sent;
        }
    }
    if (cancelled) {
        poll_until(plan_.orders.vocabulary.order.state_timeout);
    }

    for (std::size_t i = 0; i < specs.size(); ++i) {
        Execution& e = executions[i];
        const OrderSpec& spec = specs[i];
        if (e.placed == Placed::NOT_SENT || e.placed == Placed::NOT_PLACED) {
            e.certain = true;
            e.filled = 0;
        } else if (!e.entry) {
            e.certain = false;
        } else {
            const CanaryBookEntry& entry = *e.entry;
            e.filled = entry.filled;
            if (entry.state == CanaryOrderState::AMBIGUOUS || entry.filled > spec.quantity) {
                e.certain = false;
            } else if (entry.filled == spec.quantity || is_final(entry.state)) {
                e.certain = true;
            } else if (entry.state == CanaryOrderState::ABSENT && e.placed == Placed::REFUSED) {
                e.certain = true;
            } else {
                e.certain = false;  // Still working, or never seen after an unknown send.
            }
        }
        std::string line = "trend event=ORDER";
        append_field(line, "leg", to_string(legs_[spec.leg].role));
        append_field(line, "side", spec.buy ? "BUY" : "SELL");
        append_field(line, "state",
                     e.placed == Placed::NOT_PLACED ? std::string_view{"NOT_PLACED"}
                     : e.entry                      ? to_string(e.entry->state)
                                                    : std::string_view{"UNREAD"});
        append_field(line, "filled", e.filled);
        if (e.average_paise) {
            append_field(line, "avg_paise", *e.average_paise);
        }
        append_field(line, "certain", e.certain ? "YES" : "NO");
        log(std::move(line));
    }
    return executions;
}

// LIVE-TR-017. An order whose placement outcome is unknown is looked up by its
// tag: seen in the book -> placed (the normal flow follows); still absent after
// the resolve window on at least condor_uncertain_min_good_reads good reads ->
// not placed (certain, nothing filled); the book not readable enough -> it
// stays uncertain (the run stops for the operator, as before).
void TrendingFlyRun::resolve_uncertain(std::span<const OrderSpec> specs,
                                       std::vector<Execution>& executions)
{
    const auto report = [&](std::size_t i, std::string_view result,
                            std::optional<std::uint32_t> reads = std::nullopt) {
        const Execution& e = executions[i];
        std::string line = "trend event=UNCERTAIN_RESOLVED";
        append_field(line, "result", result);
        append_field(line, "leg", to_string(legs_[specs[i].leg].role));
        append_field(line, "side", specs[i].buy ? "BUY" : "SELL");
        if (e.entry) {
            append_field(line, "state", to_string(e.entry->state));
            append_field(line, "filled", e.entry->filled);
        }
        if (reads) {
            append_field(line, "good_reads", static_cast<std::uint64_t>(*reads));
        }
        log(std::move(line));
    };
    // Marks every uncertain order now seen in the book as placed; true while
    // any is still unseen.
    const auto unresolved = [&] {
        bool any = false;
        for (std::size_t i = 0; i < executions.size(); ++i) {
            Execution& e = executions[i];
            if (e.placed != Placed::UNCERTAIN) {
                continue;
            }
            if (e.entry && e.entry->state != CanaryOrderState::ABSENT) {
                e.placed = Placed::OK;
                report(i, "FOUND");
            } else {
                any = true;
            }
        }
        return any;
    };
    if (!unresolved()) {
        return;
    }
    std::vector<std::uint32_t> reads_before;
    reads_before.reserve(executions.size());
    for (std::size_t i = 0; i < executions.size(); ++i) {
        reads_before.push_back(executions[i].good_reads);
        if (executions[i].placed == Placed::UNCERTAIN) {
            std::string line = "trend event=UNCERTAIN_RESOLVE";
            append_field(line, "leg", to_string(legs_[specs[i].leg].role));
            append_field(line, "side", specs[i].buy ? "BUY" : "SELL");
            append_field(line, "window_ms", static_cast<std::uint64_t>(plan_.uncertain_resolve.count()));
            log(std::move(line));
        }
    }
    const milliseconds poll = plan_.orders.vocabulary.order.poll_interval;
    const auto deadline = clock_.now() + plan_.uncertain_resolve;
    for (;;) {
        const auto now = clock_.now();
        if (now >= deadline) {
            break;
        }
        const auto remaining = std::chrono::duration_cast<milliseconds>(deadline - now);
        clock_.sleep_for(std::clamp(remaining, milliseconds{1}, poll));
        read_book(executions);
        if (!unresolved()) {
            return;
        }
    }
    for (std::size_t i = 0; i < executions.size(); ++i) {
        Execution& e = executions[i];
        if (e.placed != Placed::UNCERTAIN) {
            continue;
        }
        const std::uint32_t reads = e.good_reads - reads_before[i];
        if (reads >= condor_uncertain_min_good_reads) {
            e.placed = Placed::NOT_PLACED;
            report(i, "ABSENT", reads);
        } else {
            report(i, "UNREADABLE", reads);
        }
    }
}

bool TrendingFlyRun::refresh_quotes()
{
    // The primary (Dhan) first; the backup (XTS market data) only while it is stale.
    if (refresh_quotes_from(plan_.ltp_file)) {
        if (on_backup_) {
            on_backup_ = false;
            log("trend event=FEED_PRIMARY");
        }
        return true;
    }
    if (plan_.ltp_backup_file.empty() || !refresh_quotes_from(plan_.ltp_backup_file)) {
        return false;
    }
    if (!on_backup_) {
        on_backup_ = true;
        log("trend event=FEED_BACKUP");
    }
    return true;
}

bool TrendingFlyRun::refresh_quotes_from(const std::string& file)
{
    auto content = read_with_retry(env_, file);
    if (!std::holds_alternative<std::string>(content)) {
        return false;
    }
    std::optional<LtpSnapshot> snapshot;
    for (std::uint32_t attempt = 0; attempt < condor_file_read_attempts; ++attempt) {
        snapshot = parse_ltp_snapshot(std::get<std::string>(content));
        if (snapshot) {
            break;
        }
        // A file caught mid-write: read it again.
        clock_.sleep_for(condor_file_retry_pause);
        content = env_.read_file(file);
        if (!std::holds_alternative<std::string>(content)) {
            return false;
        }
    }
    if (!snapshot) {
        return false;
    }
    const std::uint64_t now = env_.utc_now_ns();
    const std::uint64_t limit_ns = std::uint64_t{plan_.stale_limit_s} * 1000000000ULL;
    if (now > snapshot->written_utc_ns && now - snapshot->written_utc_ns > limit_ns) {
        return false;
    }
    for (std::size_t i = 0; i < condor_leg_count; ++i) {
        const auto found = snapshot->ltp_paise.find(legs_[i].instrument.dhan_security_id);
        if (found != snapshot->ltp_paise.end()) {
            ltp_[i] = found->second;
        }
    }
    last_fresh_ = clock_.now();
    return true;
}

std::optional<std::uint64_t> TrendingFlyRun::ltp(std::size_t leg) const
{
    return ltp_[leg];
}

bool TrendingFlyRun::buy_back(std::size_t leg)
{
    CondorLeg& l = legs_[leg];
    for (std::uint32_t attempt = 0; attempt < condor_max_buyback_attempts && l.open_qty > 0;
         ++attempt) {
        refresh_quotes();
        const std::uint64_t reference = ltp(leg).value_or(l.entry_paise);
        const OrderSpec spec{leg, true, l.open_qty,
                             condor_buyback_limit(reference, l.entry_paise, attempt,
                                                  plan_.tick_paise)};
        const std::vector<Execution> done = execute(std::span{&spec, 1}, condor_chase_window);
        if (!done[0].certain) {
            return false;
        }
        const std::uint64_t filled = std::min(done[0].filled, l.open_qty);
        // A BUY fills at or below its limit: the limit is a safe basis.
        realised_ += signed_value(l.entry_paise, done[0].average_paise.value_or(spec.limit_paise),
                                  filled);
        l.open_qty -= filled;
        persist(CondorPhase::EXITING);
    }
    log_leg_event(l.open_qty == 0 ? "CLOSED" : "NOT_CLOSED", leg);
    return l.open_qty == 0;
}

bool TrendingFlyRun::sell_hedge(std::size_t leg)
{
    CondorLeg& l = legs_[leg];
    for (std::uint32_t attempt = 0; attempt < condor_max_hedge_exit_attempts && l.open_qty > 0;
         ++attempt) {
        refresh_quotes();
        const OrderSpec spec{leg, false, l.open_qty,
                             condor_hedge_exit_limit(ltp(leg), attempt, plan_.tick_paise)};
        const std::vector<Execution> done = execute(std::span{&spec, 1}, condor_chase_window);
        if (!done[0].certain) {
            return false;
        }
        const std::uint64_t filled = std::min(done[0].filled, l.open_qty);
        // A SELL fills at or above its limit: the limit is a safe basis.
        realised_ += signed_value(done[0].average_paise.value_or(spec.limit_paise), l.entry_paise,
                                  filled);
        l.open_qty -= filled;
        persist(CondorPhase::EXITING);
    }
    log_leg_event(l.open_qty == 0 ? "CLOSED" : "NOT_CLOSED", leg);
    return l.open_qty == 0;
}

// The short first, then its hedge: the hedge is never sold while the short is
// open.
bool TrendingFlyRun::close_side(bool call_side)
{
    const std::size_t short_leg =
        leg_index(call_side ? CondorLegRole::SHORT_CE : CondorLegRole::SHORT_PE);
    const std::size_t hedge_leg =
        leg_index(call_side ? CondorLegRole::HEDGE_CE : CondorLegRole::HEDGE_PE);
    if (legs_[short_leg].open_qty > 0 && !buy_back(short_leg)) {
        return false;
    }
    if (legs_[hedge_leg].open_qty > 0 && !sell_hedge(hedge_leg)) {
        return false;
    }
    return true;
}

bool TrendingFlyRun::close_all()
{
    return close_side(true) && close_side(false);
}

bool TrendingFlyRun::enter()
{
    persist(CondorPhase::ENTERING);
    if (!refresh_quotes() || !ltp(leg_index(CondorLegRole::SHORT_CE)) ||
        !ltp(leg_index(CondorLegRole::SHORT_PE))) {
        log("trend step=ENTRY result=FAIL error=QUOTE_UNAVAILABLE");
        outcome_ = CondorOutcome::FAIL;
        return false;
    }

    // Hedges first (RMS order).
    const std::size_t hedges[] = {leg_index(CondorLegRole::HEDGE_CE),
                                  leg_index(CondorLegRole::HEDGE_PE)};
    std::vector<OrderSpec> specs;
    for (const std::size_t leg : hedges) {
        specs.push_back(OrderSpec{
            leg, true, quantity_[leg],
            condor_hedge_entry_limit(ltp(leg), plan_.hedge_cap_paise, plan_.tick_paise)});
    }
    std::vector<Execution> done = execute(specs, condor_fill_window);
    bool certain = true;
    bool complete = true;
    for (std::size_t i = 0; i < specs.size(); ++i) {
        CondorLeg& l = legs_[specs[i].leg];
        // An uncertain order counts as fully open in the state file.
        l.open_qty = done[i].certain ? done[i].filled : specs[i].quantity;
        l.entry_paise = done[i].average_paise.value_or(specs[i].limit_paise);
        certain = certain && done[i].certain;
        complete = complete && done[i].certain && done[i].filled == specs[i].quantity;
    }
    persist(CondorPhase::ENTERING);
    if (!certain) {
        log("trend step=HEDGES result=FAIL error=ORDER_UNCERTAIN");
        outcome_ = CondorOutcome::MANUAL_ACTION_REQUIRED;
        return false;
    }
    if (!complete) {
        log("trend step=HEDGES result=FAIL error=NOT_FILLED");
        if (flat()) {
            outcome_ = CondorOutcome::FAIL;
            return false;
        }
        close_all();
        outcome_ = CondorOutcome::MANUAL_ACTION_REQUIRED;
        return false;
    }
    log("trend step=HEDGES result=PASS");

    // Shorts, with fresh quotes.
    if (!refresh_quotes()) {
        log("trend step=SHORTS result=FAIL error=QUOTE_STALE");
        close_all();
        outcome_ = CondorOutcome::MANUAL_ACTION_REQUIRED;
        return false;
    }
    if (!sell_shorts()) {
        return false;
    }
    const std::size_t shorts[] = {leg_index(CondorLegRole::SHORT_CE),
                                  leg_index(CondorLegRole::SHORT_PE)};
    for (const std::size_t leg : shorts) {
        std::string line = "trend step=SHORTS result=PASS";
        append_field(line, "leg", to_string(legs_[leg].role));
        append_field(line, "qty", legs_[leg].open_qty);
        append_field(line, "entry_paise", legs_[leg].entry_paise);
        append_field(line, "stop_paise", legs_[leg].stop_paise);
        log(std::move(line));
    }
    persist(CondorPhase::OPEN);
    return true;
}

// SELL both shorts (hedges already filled). LIVE-TR-017: the part of a short
// not filled in the fill window (cancelled and confirmed by execute()) is
// re-placed at a fresh limit from the current LTP, up to
// plan_.short_reprice_tries times, while the new limit + short_max_slip is at
// or above the first limit. Fills across tries are summed; the entry price is
// their quantity-weighted average (rounded down: never above what was
// received). Returns false (outcome set, unwound when certain) unless both
// shorts are fully filled.
bool TrendingFlyRun::sell_shorts()
{
    constexpr std::size_t count = 2;
    const std::array<std::size_t, count> shorts{leg_index(CondorLegRole::SHORT_CE),
                                                leg_index(CondorLegRole::SHORT_PE)};
    std::array<std::uint64_t, count> first_limit{};
    std::array<std::uint64_t, count> filled{};
    std::array<std::uint64_t, count> notional{};  // Sum of fill qty x price (paise).
    std::array<std::uint64_t, count> unknown{};   // Qty of an uncertain order.
    bool certain = true;
    const auto complete = [&] {
        return filled[0] == quantity_[shorts[0]] && filled[1] == quantity_[shorts[1]];
    };
    for (std::uint32_t round = 0; round <= plan_.short_reprice_tries; ++round) {
        if (round > 0 && !refresh_quotes()) {
            log("trend event=REPRICE result=STOP error=QUOTE_STALE");
            break;
        }
        std::vector<OrderSpec> specs;
        std::vector<std::size_t> slot;
        bool stop = false;
        for (std::size_t k = 0; k < count; ++k) {
            const std::size_t leg = shorts[k];
            const std::uint64_t remaining = quantity_[leg] - filled[k];
            if (remaining == 0) {
                continue;
            }
            // The entry checked both shorts' quotes; a quote is never cleared.
            const std::uint64_t limit =
                condor_short_entry_limit(ltp(leg).value_or(0), plan_.tick_paise);
            if (round == 0) {
                first_limit[k] = limit;
            } else {
                std::string line = "trend event=REPRICE";
                append_field(line, "leg", to_string(legs_[leg].role));
                append_field(line, "attempt", static_cast<std::uint64_t>(round));
                append_field(line, "qty", remaining);
                append_field(line, "limit_paise", limit);
                append_field(line, "first_limit_paise", first_limit[k]);
                if (!condor_reprice_allowed(first_limit[k], limit, plan_.short_max_slip_paise)) {
                    append_field(line, "result", "STOP");
                    append_field(line, "error", "BEYOND_MAX_SLIP");
                    stop = true;
                }
                log(std::move(line));
            }
            specs.push_back(OrderSpec{leg, false, remaining, limit});
            slot.push_back(k);
        }
        if (stop || specs.empty()) {
            break;
        }
        const std::vector<Execution> done = execute(specs, condor_fill_window);
        for (std::size_t i = 0; i < specs.size(); ++i) {
            const std::size_t k = slot[i];
            // A SELL limit fills at or above its limit: the limit is a safe basis
            // when the book gives no (or a zero) average price.
            const bool priced = done[i].average_paise && *done[i].average_paise > 0;
            if (!done[i].average_paise) {
                std::string line = "trend event=PRICE_FALLBACK";
                append_field(line, "leg", to_string(legs_[specs[i].leg].role));
                log(std::move(line));
            }
            if (!done[i].certain) {
                certain = false;
                unknown[k] = specs[i].quantity;  // Counts as fully open.
                continue;
            }
            const std::uint64_t got = std::min(done[i].filled, specs[i].quantity);
            filled[k] += got;
            notional[k] += got * (priced ? *done[i].average_paise : specs[i].limit_paise);
        }
        for (std::size_t k = 0; k < count; ++k) {
            CondorLeg& l = legs_[shorts[k]];
            l.open_qty = filled[k] + unknown[k];
            l.entry_paise = filled[k] > 0 ? notional[k] / filled[k] : first_limit[k];
            l.stop_paise = trend_stop_paise(l.entry_paise, stop_mult_);
        }
        persist(CondorPhase::ENTERING);
        if (!certain || complete()) {
            break;
        }
    }
    if (!certain) {
        log("trend step=SHORTS result=FAIL error=ORDER_UNCERTAIN");
        outcome_ = CondorOutcome::MANUAL_ACTION_REQUIRED;
        return false;
    }
    if (!complete()) {
        log("trend step=SHORTS result=FAIL error=NOT_FILLED");
        close_all();
        outcome_ = CondorOutcome::MANUAL_ACTION_REQUIRED;
        return false;
    }
    return true;
}

bool TrendingFlyRun::hold()
{
    const milliseconds poll = plan_.orders.vocabulary.order.poll_interval;
    const auto stale_limit = std::chrono::seconds{plan_.stale_limit_s};
    auto last_pnl_log = clock_.now();
    for (;;) {
        if (flat()) {
            return true;
        }
        clock_.sleep_for(poll);
        const std::optional<std::uint32_t> minute = env_.local_minute();
        if (!minute || *minute >= plan_.exit_minute) {
            log(minute ? "trend event=TIME_EXIT" : "trend event=TIME_EXIT error=CLOCK_UNAVAILABLE");
            return close_all();
        }
        if (env_.operator_exit_requested()) {
            log("trend event=OPERATOR_EXIT");
            return close_all();
        }
        if (kill_switch_active(env_, plan_.kill_file)) {
            log("trend event=KILL_SWITCH");
            return close_all();
        }
        if (kill_switch_active(env_, run_kill_file_)) {
            log("trend event=RUN_KILL");
            return close_all();
        }
        const bool quotes_fresh = refresh_quotes();
        if (!quotes_fresh && clock_.now() - last_fresh_ > stale_limit) {
            if (!plan_.stale_alert_only) {
                log("trend event=FEED_STALE");
                return close_all();
            }
            if (!stale_alerted_) {
                stale_alerted_ = true;
                log("trend event=FEED_STALE action=ALERT_ONLY stop_loss=BLIND close=MANUAL");
            }
        } else if (quotes_fresh && stale_alerted_) {
            stale_alerted_ = false;
            log("trend event=FEED_RESTORED");
        }
        for (const bool call_side : {true, false}) {
            const std::size_t short_leg =
                leg_index(call_side ? CondorLegRole::SHORT_CE : CondorLegRole::SHORT_PE);
            const CondorLeg& s = legs_[short_leg];
            const std::optional<std::uint64_t> price = ltp(short_leg);
            // --side-stop-mult=0 (LIVE-TR-017): no per-side stop.
            if (stop_mult_ == 0 || s.open_qty == 0 || !price || *price < s.stop_paise) {
                continue;
            }
            std::string line = "trend event=STOP_LOSS";
            append_field(line, "leg", to_string(s.role));
            append_field(line, "ltp_paise", *price);
            append_field(line, "stop_paise", s.stop_paise);
            log(std::move(line));
            if (!close_side(call_side)) {
                return false;
            }
            persist(flat() ? CondorPhase::FLAT : CondorPhase::OPEN);
        }
        if (flat()) {
            return true;
        }
        const std::optional<std::int64_t> pnl = trend_mark_to_market(legs_, ltp_, realised_);
        if (pnl && clock_.now() - last_pnl_log >= trend_pnl_log_interval) {
            std::string line = "trend event=PNL";
            append_signed(line, "mtm_paise", *pnl);
            append_signed(line, "realised_paise", realised_);
            log(std::move(line));
            last_pnl_log = clock_.now();
        }
        // --profit-target=0 (LIVE-TR-017): no profit target.
        if (target_ != 0 && pnl && *pnl >= static_cast<std::int64_t>(target_)) {
            std::string line = "trend event=PROFIT_TARGET";
            append_signed(line, "mtm_paise", *pnl);
            append_field(line, "target_paise", target_);
            log(std::move(line));
            return close_all();
        }
    }
}

CondorOutcome TrendingFlyRun::run()
{
    if (!login()) {
        return CondorOutcome::FAIL;
    }
    if (adopt_) {
        // LIVE-TR-025: the legs are already open (carried overnight); no entry order. One line per leg in the
        // shape of a filled opening order, so a run log reader can rebuild the position.
        for (const CondorLeg& l : legs_) {
            std::string line = "trend event=ADOPTED";
            append_field(line, "leg", to_string(l.role));
            append_field(line, "side", is_short(leg_index(l.role)) ? "SELL" : "BUY");
            append_field(line, "filled", l.open_qty);
            append_field(line, "avg_paise", l.entry_paise);
            append_field(line, "strike_paise", l.instrument.key.strike_paise);
            log(std::move(line));
        }
        persist(CondorPhase::OPEN);
    } else if (!enter()) {
        persist(outcome_ == CondorOutcome::FAIL ? CondorPhase::FLAT : CondorPhase::MANUAL);
        return outcome_;
    }
    if (!hold() || !flat()) {
        persist(CondorPhase::MANUAL);
        return CondorOutcome::MANUAL_ACTION_REQUIRED;
    }
    persist(CondorPhase::FLAT);
    return CondorOutcome::PASS;
}

// ---------------------------------------------------------------------------
// Command-line driver
// ---------------------------------------------------------------------------

namespace {

std::string refusal(std::string_view what, std::string_view kind)
{
    std::string line = "trend refused:";
    append_field(line, what, kind);
    return line;
}

int config_failure(CondorEnvironment& environment, const ConfigError& error)
{
    std::string line = refusal("config_error", to_string(error.kind));
    if (!error.key.empty()) {
        append_field(line, "key", error.key);
    }
    environment.err(line);
    return condor_exit_setup_failed;
}

std::optional<std::string> compose_target(const RestConfig& config, std::string_view base,
                                          std::string_view path)
{
    std::string target{base};
    target.append(path);
    const EndpointResult parsed = parse_endpoint(target, Scheme::HTTPS);
    const auto* endpoint = std::get_if<Endpoint>(&parsed);
    if (endpoint == nullptr || !same_origin(*endpoint, config.base) ||
        !endpoint->path_and_query.starts_with(config.base.path_and_query)) {
        return std::nullopt;
    }
    return target;
}

int file_failure(CondorEnvironment& environment, std::string_view file, MasterFileError e)
{
    std::string line = refusal("file_error", to_string(e));
    append_field(line, "file", file);
    environment.err(line);
    return condor_exit_setup_failed;
}

// LIVE-TR-025: one leg of a released run's state file.
struct AdoptedLeg {
    CondorLegRole role{CondorLegRole::HEDGE_CE};
    std::string expiry;
    std::uint64_t strike_paise{0};
    OptionType type{OptionType::CALL};
    std::uint64_t xts_id{0};
    std::uint64_t dhan_id{0};
    std::uint64_t open_qty{0};
    std::uint64_t entry_paise{0};
};

std::optional<std::uint64_t> adopt_number(const std::optional<std::string>& text)
{
    if (!text || text->empty() || text->size() > 18) {
        return std::nullopt;
    }
    std::uint64_t v = 0;
    for (const char c : *text) {
        if (c < '0' || c > '9') {
            return std::nullopt;
        }
        v = v * 10 + static_cast<std::uint64_t>(c - '0');
    }
    return v;
}

// The four legs of a condor_active_state/1 record in phase OPEN, indexed by leg_index(role); else the refusal kind.
std::variant<std::array<AdoptedLeg, condor_leg_count>, std::string_view> read_adopt_state(std::string_view text)
{
    const std::string schema_path[] = {"schema"};
    const auto schema = read_json_scalar(text, schema_path);
    if (!std::holds_alternative<std::string>(schema) || std::get<std::string>(schema) != "condor_active_state/1") {
        return std::string_view{"ADOPT_STATE_UNREADABLE"};
    }
    const std::optional<std::string> phase = read_condor_state_phase(text);
    if (!phase || *phase != to_string(CondorPhase::OPEN)) {
        return std::string_view{"ADOPT_STATE_NOT_OPEN"};
    }
    const std::string legs_path[] = {"legs"};
    const std::string fields[] = {"role",           "expiry",   "strike_paise", "option_type", "xts_instrument_id",
                                  "dhan_security_id", "open_qty", "entry_paise"};
    const auto rows = read_json_object_rows(text, legs_path, fields);
    if (!std::holds_alternative<std::vector<std::vector<std::optional<std::string>>>>(rows)) {
        return std::string_view{"ADOPT_STATE_UNREADABLE"};
    }
    const auto& list = std::get<std::vector<std::vector<std::optional<std::string>>>>(rows);
    if (list.size() != condor_leg_count) {
        return std::string_view{"ADOPT_LEGS_INVALID"};
    }
    std::array<AdoptedLeg, condor_leg_count> out{};
    std::array<bool, condor_leg_count> seen{};
    for (const auto& row : list) {
        AdoptedLeg a;
        bool known = false;
        for (const CondorLegRole r : {CondorLegRole::HEDGE_CE, CondorLegRole::HEDGE_PE, CondorLegRole::SHORT_CE,
                                      CondorLegRole::SHORT_PE}) {
            if (row[0] && *row[0] == to_string(r)) {
                a.role = r;
                known = true;
            }
        }
        const auto strike = adopt_number(row[2]);
        const auto xts = adopt_number(row[4]);
        const auto dhan = adopt_number(row[5]);
        const auto qty = adopt_number(row[6]);
        const auto entry = adopt_number(row[7]);
        const bool call = row[3] && *row[3] == "CALL";
        const bool put = row[3] && *row[3] == "PUT";
        if (!known || seen[leg_index(a.role)] || !row[1] || !parse_master_date(*row[1]) || !strike || !xts ||
            !dhan || !qty || !entry || *qty == 0 || *entry == 0 || (!call && !put)) {
            return std::string_view{"ADOPT_LEGS_INVALID"};
        }
        const bool call_role = a.role == CondorLegRole::HEDGE_CE || a.role == CondorLegRole::SHORT_CE;
        if (call_role != call) {
            return std::string_view{"ADOPT_LEGS_INVALID"};
        }
        a.expiry = *row[1];
        a.strike_paise = *strike;
        a.type = call ? OptionType::CALL : OptionType::PUT;
        a.xts_id = *xts;
        a.dhan_id = *dhan;
        a.open_qty = *qty;
        a.entry_paise = *entry;
        seen[leg_index(a.role)] = true;
        out[leg_index(a.role)] = std::move(a);
    }
    return out;
}

int run_cli(std::span<const std::string_view> args, CondorEnvironment& environment)
{
    auto parsed = parse_trend_arguments(args);
    if (const auto* failure = std::get_if<DrillArgFailure>(&parsed)) {
        std::string line = refusal("argument_error", to_string(failure->kind));
        if (failure->argument < args.size()) {
            append_field(line, "argument", static_cast<std::uint64_t>(failure->argument + 1));
        }
        if (!failure->flag.empty()) {
            append_field(line, "flag", failure->flag);
        }
        environment.err(line);
        environment.err(trend_usage());
        return condor_exit_refused;
    }
    const TrendOptions& trend = std::get<TrendOptions>(parsed);
    const CondorOptions& options = trend.base;
    const TrendMode mode = *trend.mode;
    std::array<std::uint64_t, condor_leg_count> quantity = trend_leg_quantities(mode);
    if (trend.ce_lots && trend.pe_lots) {
        quantity[leg_index(CondorLegRole::HEDGE_CE)] = *trend.ce_lots * condor_lot_size;
        quantity[leg_index(CondorLegRole::SHORT_CE)] = *trend.ce_lots * condor_lot_size;
        quantity[leg_index(CondorLegRole::HEDGE_PE)] = *trend.pe_lots * condor_lot_size;
        quantity[leg_index(CondorLegRole::SHORT_PE)] = *trend.pe_lots * condor_lot_size;
    }
    if (const auto refused = check_condor_guard(options)) {
        environment.err(refusal("guard", to_string(*refused)));
        environment.err(trend_usage());
        return condor_exit_refused;
    }
    const LayeredConfigSource source{options.config, environment.configuration()};
    const std::uint64_t tick = *options.tick_paise;

    // An earlier run that did not end flat blocks a new entry.
    {
        auto state = environment.read_file(*options.state_file);
        if (const auto* e = std::get_if<MasterFileError>(&state)) {
            if (*e != MasterFileError::NOT_FOUND) {
                return file_failure(environment, "STATE", *e);
            }
        } else {
            const std::optional<std::string> phase =
                read_condor_state_phase(std::get<std::string>(state));
            if (!phase || *phase != to_string(CondorPhase::FLAT)) {
                environment.err(refusal("state_error", "OPEN_STATE_FOUND"));
                environment.err("trend: the state file shows a run that did not end flat; check "
                                "the dealer terminal, then remove or reset the state file");
                return condor_exit_refused;
            }
        }
    }

    // LIVE-TR-025: the released run to take back (its own file, never the new run's state file).
    std::optional<std::array<AdoptedLeg, condor_leg_count>> adopted;
    if (trend.adopt_state) {
        if (!is_valid_condor_file_path(*trend.adopt_state) || *trend.adopt_state == *options.state_file) {
            environment.err(refusal("adopt_error", "ADOPT_PATH_INVALID"));
            return condor_exit_refused;
        }
        auto text = environment.read_file(*trend.adopt_state);
        if (const auto* e = std::get_if<MasterFileError>(&text)) {
            return file_failure(environment, "ADOPT", *e);
        }
        auto legs = read_adopt_state(std::get<std::string>(text));
        if (const auto* kind = std::get_if<std::string_view>(&legs)) {
            environment.err(refusal("adopt_error", *kind));
            return condor_exit_refused;
        }
        adopted = std::get<std::array<AdoptedLeg, condor_leg_count>>(std::move(legs));
        for (const AdoptedLeg& a : *adopted) {
            if (a.open_qty != quantity[leg_index(a.role)]) {
                std::string line = refusal("adopt_error", "ADOPT_QTY_MISMATCH");
                append_field(line, "leg", to_string(a.role));
                append_field(line, "file_qty", a.open_qty);
                append_field(line, "run_qty", quantity[leg_index(a.role)]);
                environment.err(line);
                return condor_exit_refused;
            }
        }
    }

    // Masters and instruments.
    auto dhan_format = load_master_format(source, master_prefix_dhan);
    if (const auto* e = std::get_if<ConfigError>(&dhan_format)) {
        return config_failure(environment, *e);
    }
    auto xts_format = load_master_format(source, master_prefix_xts);
    if (const auto* e = std::get_if<ConfigError>(&xts_format)) {
        return config_failure(environment, *e);
    }
    const std::string underlying = std::get<MasterFormat>(dhan_format).underlying_value;
    InstrumentMapper mapper{std::get<MasterFormat>(std::move(dhan_format)),
                            std::get<MasterFormat>(std::move(xts_format))};
    const std::pair<std::string_view, const std::string*> masters[] = {
        {"DHAN", &*options.dhan_master}, {"XTS", &*options.xts_master}};
    for (const auto& [name, path] : masters) {
        auto content = environment.read_file(*path);
        if (const auto* e = std::get_if<MasterFileError>(&content)) {
            return file_failure(environment, name, *e);
        }
        const std::string& text = std::get<std::string>(content);
        auto loaded = name == "DHAN" ? mapper.load_dhan_master(text) : mapper.load_xts_master(text);
        if (const auto* e = std::get_if<MasterLoadError>(&loaded)) {
            std::string line = refusal("master_error", to_string(e->kind));
            append_field(line, "master", name);
            append_field(line, "line", static_cast<std::uint64_t>(e->line));
            environment.err(line);
            return condor_exit_setup_failed;
        }
    }

    auto health = read_with_retry(environment, *options.spot_file);
    if (const auto* e = std::get_if<MasterFileError>(&health)) {
        return file_failure(environment, "SPOT", *e);
    }
    const std::optional<std::uint64_t> spot =
        parse_spot_from_health_json(std::get<std::string>(health));
    const std::optional<std::uint64_t> spot_atm =
        spot ? condor_atm_strike_paise(*spot) : std::nullopt;
    if (!spot_atm || *spot_atm <= options.hedge_distance_paise + 2 * condor_strike_step_paise *
                                                                  atm_candidate_strikes_each_side) {
        environment.err(refusal("spot_error", "SPOT_UNAVAILABLE"));
        return condor_exit_setup_failed;
    }
    const std::optional<std::string> date = environment.run_date();
    if (!date || !parse_master_date(*date) || date->size() != 10) {
        environment.err(refusal("setup_error", "RUN_DATE_UNAVAILABLE"));
        return condor_exit_setup_failed;
    }
    // Strategy 28: --expiry-rank=1 takes the expiry after the nearest (same rules, both sides must agree).
    const auto pick_expiry = [&](OptionType type) {
        return trend.expiry_rank == 0
                   ? mapper.nearest_expiry(underlying, type, *date)
                   : mapper.ranked_expiry(underlying, type, *date,
                                          static_cast<std::size_t>(trend.expiry_rank));
    };
    const std::optional<std::string> expiry = pick_expiry(OptionType::CALL);
    if (!expiry || pick_expiry(OptionType::PUT) != expiry) {
        environment.err(refusal("instrument_error", "EXPIRY_NOT_FOUND"));
        return condor_exit_setup_failed;
    }

    // Quotes.
    auto ltp_text = read_with_retry(environment, *options.ltp_file);
    if (const auto* e = std::get_if<MasterFileError>(&ltp_text)) {
        return file_failure(environment, "LTP", *e);
    }
    const std::optional<LtpSnapshot> snapshot = parse_ltp_snapshot(std::get<std::string>(ltp_text));
    if (!snapshot) {
        environment.err(refusal("quote_error", "SNAPSHOT_UNREADABLE"));
        return condor_exit_setup_failed;
    }

    // ATM from option prices (smallest |CE - PE|), spot-rounded as the fallback.
    const AtmChoice atm_choice =
        choose_condor_atm(mapper, underlying, *expiry, *spot_atm, *snapshot);
    // --atm-strike (LIVE-TR-017): the orchestrator's ATM, within 100 points of
    // the engine's own choice and listed (CE and PE) in both masters; else
    // refused before anything is read or sent.
    if (trend.atm_strike_paise && !adopted) {
        const std::uint64_t want = *trend.atm_strike_paise;
        const std::uint64_t own = atm_choice.strike_paise;
        const std::uint64_t gap = want > own ? want - own : own - want;
        const char* error = nullptr;
        if (gap > trend_max_atm_override_paise) {
            error = "ATM_STRIKE_OUT_OF_RANGE";
        } else if (!mapper.resolve(OptionContractKey{underlying, *expiry, want, OptionType::CALL}) ||
                   !mapper.resolve(OptionContractKey{underlying, *expiry, want, OptionType::PUT})) {
            error = "ATM_STRIKE_NOT_IN_MASTER";
        }
        if (error != nullptr) {
            std::string line = refusal("argument_error", error);
            append_field(line, "atm_strike_paise", want);
            append_field(line, "engine_atm_paise", own);
            environment.err(line);
            environment.err(trend_usage());
            return condor_exit_refused;
        }
    }
    const std::optional<std::uint64_t> atm{trend.atm_strike_paise.value_or(atm_choice.strike_paise)};

    // Absolute hedge strikes override the distance; each must stay on its side
    // of the ATM strike and within the distance envelope.
    const std::uint64_t hedge_ce =
        options.hedge_ce_strike_paise.value_or(*atm + options.hedge_distance_paise);
    const std::uint64_t hedge_pe =
        options.hedge_pe_strike_paise.value_or(*atm - options.hedge_distance_paise);
    const auto in_envelope = [](std::uint64_t distance) {
        return distance >= condor_min_hedge_distance_paise &&
               distance <= condor_max_hedge_distance_paise;
    };
    // Both shorts at ATM + shift x 50 (default ATM); --strangle-steps then moves the CE
    // short up and the PE short down by n x 50. Each hedge beyond its short.
    const std::int64_t shift_paise =
        trend.short_shift_steps * static_cast<std::int64_t>(condor_strike_step_paise);
    const std::int64_t strangle_paise =
        trend.strangle_steps * static_cast<std::int64_t>(condor_strike_step_paise);
    const std::uint64_t short_ce_strike =
        static_cast<std::uint64_t>(static_cast<std::int64_t>(*atm) + shift_paise + strangle_paise);
    // Strategy 29: --pe-shift-steps moves only the PE short (+1 = PE at ATM + 50, CE stays).
    const std::int64_t pe_shift_paise =
        trend.pe_shift_steps * static_cast<std::int64_t>(condor_strike_step_paise);
    const std::uint64_t short_pe_strike = static_cast<std::uint64_t>(
        static_cast<std::int64_t>(*atm) + shift_paise - strangle_paise + pe_shift_paise);
    if (!adopted && (hedge_ce <= *atm || hedge_pe >= *atm || !in_envelope(hedge_ce - *atm) ||
                     !in_envelope(*atm - hedge_pe) || hedge_ce <= short_ce_strike || hedge_pe >= short_pe_strike)) {
        environment.err(refusal("argument_error", "HEDGE_STRIKE_OUT_OF_RANGE"));
        return condor_exit_setup_failed;
    }
    // LIVE-TR-025: the adopted legs replace the selection; they must be on this run's expiry and each hedge beyond
    // its short (the carried position is not re-chosen, only checked).
    if (adopted) {
        const AdoptedLeg& hce = (*adopted)[leg_index(CondorLegRole::HEDGE_CE)];
        const AdoptedLeg& hpe = (*adopted)[leg_index(CondorLegRole::HEDGE_PE)];
        const AdoptedLeg& sce = (*adopted)[leg_index(CondorLegRole::SHORT_CE)];
        const AdoptedLeg& spe = (*adopted)[leg_index(CondorLegRole::SHORT_PE)];
        const bool same_expiry = std::all_of(adopted->begin(), adopted->end(),
                                             [&](const AdoptedLeg& a) { return a.expiry == *expiry; });
        if (!same_expiry) {
            std::string line = refusal("adopt_error", "ADOPT_EXPIRY_MISMATCH");
            append_field(line, "expiry", *expiry);
            append_field(line, "file_expiry", sce.expiry);
            environment.err(line);
            return condor_exit_refused;
        }
        if (hce.strike_paise <= sce.strike_paise || hpe.strike_paise >= spe.strike_paise) {
            environment.err(refusal("adopt_error", "ADOPT_LEGS_INVALID"));
            return condor_exit_refused;
        }
    }

    TrendPlan trend_plan;
    trend_plan.mode = mode;
    trend_plan.quantity = quantity;
    trend_plan.profit_target_paise = trend.profit_target_paise;
    trend_plan.side_stop_mult = trend.side_stop_mult;
    CondorPlan& plan = trend_plan.base;
    struct Wanted {
        CondorLegRole role;
        std::uint64_t strike;
        OptionType type;
    };
    std::array<Wanted, condor_leg_count> wanted{{
        {CondorLegRole::HEDGE_CE, hedge_ce, OptionType::CALL},
        {CondorLegRole::HEDGE_PE, hedge_pe, OptionType::PUT},
        {CondorLegRole::SHORT_CE, short_ce_strike, OptionType::CALL},
        {CondorLegRole::SHORT_PE, short_pe_strike, OptionType::PUT},
    }};
    if (adopted) {
        for (Wanted& w : wanted) {
            w.strike = (*adopted)[leg_index(w.role)].strike_paise;
        }
    }
    for (const auto& w : wanted) {
        const std::optional<MappedInstrument> m =
            mapper.resolve(OptionContractKey{underlying, *expiry, w.strike, w.type});
        std::string line;
        if (!m) {
            line = refusal("instrument_error", "NOT_FOUND");
        } else if (m->lot_size != condor_lot_size) {
            line = refusal("instrument_error", "LOT_SIZE_MISMATCH");
        } else if (m->tick_size_paise != 0 && m->tick_size_paise != tick) {
            line = refusal("instrument_error", "TICK_MISMATCH");
        } else if (m->xts_instrument_id > canary_max_instrument_id ||
                   m->dhan_security_id > canary_max_instrument_id) {
            line = refusal("instrument_error", "ID_INVALID");
        }
        if (!line.empty()) {
            append_field(line, "leg", to_string(w.role));
            append_field(line, "strike_paise", w.strike);
            environment.err(line);
            return condor_exit_setup_failed;
        }
        CondorLeg& leg = plan.legs[leg_index(w.role)];
        leg.role = w.role;
        leg.instrument = *m;
        if (adopted) {
            const AdoptedLeg& a = (*adopted)[leg_index(w.role)];
            if (m->xts_instrument_id != a.xts_id || m->dhan_security_id != a.dhan_id) {
                std::string mismatch = refusal("adopt_error", "ADOPT_ID_MISMATCH");
                append_field(mismatch, "leg", to_string(w.role));
                append_field(mismatch, "master_xts_id", m->xts_instrument_id);
                append_field(mismatch, "file_xts_id", a.xts_id);
                environment.err(mismatch);
                return condor_exit_refused;
            }
            leg.open_qty = a.open_qty;
            leg.entry_paise = a.entry_paise;
            leg.stop_paise = is_short(leg_index(w.role)) ? trend_stop_paise(a.entry_paise, trend.side_stop_mult) : 0;
        }
    }
    trend_plan.adopt = adopted.has_value();

    const std::uint64_t now_ns = environment.utc_now_ns();
    const std::uint64_t age_s =
        now_ns > snapshot->written_utc_ns ? (now_ns - snapshot->written_utc_ns) / 1000000000ULL : 0;

    std::string head = "trend plan";
    append_field(head, "strategy", mode == TrendMode::DOWN ? "2_TRENDING_DOWN" : "3_TRENDING_UP");
    append_field(head, "trend", to_string(mode));
    append_field(head, "run", options.dry_run ? "DRY_RUN" : "LIVE");
    append_field(head, "expiry", *expiry);
    append_field(head, "expiry_rank", trend.expiry_rank);
    append_field(head, "pe_shift_steps", std::string_view{std::to_string(trend.pe_shift_steps)});
    append_field(head, "adopt", adopted ? "YES_NO_ENTRY" : "NO");
    append_field(head, "spot_paise", *spot);
    append_field(head, "atm_paise", *atm);
    append_field(head, "atm_method", trend.atm_strike_paise  ? "OVERRIDE"
                                     : atm_choice.from_prices ? "MIN_CE_PE_GAP"
                                                              : "SPOT_ROUNDED");
    if (trend.atm_strike_paise) {
        append_field(head, "engine_atm_paise", atm_choice.strike_paise);
    }
    append_field(head, "spot_atm_paise", *spot_atm);
    if (atm_choice.synthetic_future_paise) {
        append_field(head, "synthetic_future_paise",
                     std::string_view{std::to_string(*atm_choice.synthetic_future_paise)});
    }
    if (trend.profit_target_paise == 0) {
        append_field(head, "profit_target_paise", "NONE");
    } else {
        append_field(head, "profit_target_paise", trend.profit_target_paise);
    }
    append_field(head, "snapshot_age_s", age_s);
    append_field(head, "exit_minute", static_cast<std::uint64_t>(options.exit_minute));
    if (trend.side_stop_mult == 0) {
        append_field(head, "side_stop_mult_x100", "NONE");
    } else {
        append_field(head, "side_stop_mult_x100", trend.side_stop_mult);
    }
    append_field(head, "short_reprice_tries", static_cast<std::uint64_t>(options.short_reprice_tries));
    append_field(head, "short_max_slip_paise", options.short_max_slip_paise);
    environment.out(head);
    std::array<std::optional<std::uint64_t>, condor_leg_count> quotes{};
    for (std::size_t i = 0; i < condor_leg_count; ++i) {
        const CondorLeg& leg = plan.legs[i];
        const auto found = snapshot->ltp_paise.find(leg.instrument.dhan_security_id);
        if (found != snapshot->ltp_paise.end()) {
            quotes[i] = found->second;
        }
        std::string line = "trend plan";
        append_field(line, "leg", to_string(leg.role));
        append_field(line, "strike_paise", leg.instrument.key.strike_paise);
        append_field(line, "qty", quantity[i]);
        append_field(line, "lots", quantity[i] / condor_lot_size);
        if (adopted) {
            append_field(line, "adopted_entry_paise", leg.entry_paise);
        }
        append_field(line, "ltp_paise",
                     quotes[i] ? std::string_view{std::to_string(*quotes[i])}
                               : std::string_view{"NONE"});
        if (is_short(i)) {
            append_field(line, "side", "SELL");
            if (quotes[i]) {
                const std::uint64_t limit = condor_short_entry_limit(*quotes[i], tick);
                append_field(line, "limit_paise", limit);
                if (trend.side_stop_mult == 0) {
                    append_field(line, "stop_if_filled_at_limit_paise", "NONE");
                } else {
                    append_field(line, "stop_if_filled_at_limit_paise",
                                 trend_stop_paise(limit, trend.side_stop_mult));
                }
            }
        } else {
            append_field(line, "side", "BUY");
            append_field(line, "limit_paise",
                         condor_hedge_entry_limit(quotes[i], options.hedge_cap_paise, tick));
        }
        environment.out(line);
    }
    const bool shorts_quoted = quotes[leg_index(CondorLegRole::SHORT_CE)].has_value() &&
                               quotes[leg_index(CondorLegRole::SHORT_PE)].has_value();
    const bool fresh = age_s <= options.stale_limit_s;
    if (options.dry_run) {
        std::string line = "trend dry_run=COMPLETE orders=NONE";
        append_field(line, "shorts_quoted", shorts_quoted ? "YES" : "NO");
        append_field(line, "snapshot_fresh", fresh ? "YES" : "NO");
        environment.out(line);
        return condor_exit_pass;
    }
    if (!shorts_quoted || !fresh) {
        environment.err(refusal("quote_error", !fresh ? "SNAPSHOT_STALE" : "SHORT_QUOTE_MISSING"));
        return condor_exit_setup_failed;
    }
    const std::string kill_file = source.get(key_kill_switch_file).value_or(std::string{});
    if (kill_switch_active(environment, kill_file)) {
        environment.err(refusal("risk_error", "KILL_SWITCH_ACTIVE"));
        environment.err("trend: the account kill switch is active for today; no new entry");
        return condor_exit_refused;
    }
    // LIVE-TR-017: this run's own kill file (the orchestrator).
    const std::string run_kill_file = source.get(key_run_kill_file).value_or(std::string{});
    if (!run_kill_file.empty() && !is_valid_condor_file_path(run_kill_file)) {
        return config_failure(environment, ConfigError{ConfigErrorKind::INVALID_VALUE,
                                                       std::string{key_run_kill_file}});
    }
    if (kill_switch_active(environment, run_kill_file)) {
        environment.err(refusal("risk_error", "RUN_KILL_ACTIVE"));
        environment.err("trend: the run kill file is active for today; no new entry");
        return condor_exit_refused;
    }
    const std::optional<std::uint32_t> minute = environment.local_minute();
    if (!minute || *minute < condor_entry_open_minute || *minute >= options.exit_minute) {
        environment.err(refusal("window_error", "OUTSIDE_ENTRY_WINDOW"));
        return condor_exit_refused;
    }

    // Configuration: nothing is taken or created while any value is wrong.
    auto loaded = load_rest_config(source);
    if (const auto* e = std::get_if<ConfigError>(&loaded)) {
        return config_failure(environment, *e);
    }
    const RestConfig rest_config = std::get<RestConfig>(std::move(loaded));
    auto session_vocabulary = load_drill_rest_vocabulary(source);
    if (const auto* e = std::get_if<ConfigError>(&session_vocabulary)) {
        return config_failure(environment, *e);
    }
    auto vocabulary = load_strategy_vocabulary(source);
    if (const auto* e = std::get_if<ConfigError>(&vocabulary)) {
        return config_failure(environment, *e);
    }
    const std::optional<std::string> price_field = source.get(key_condor_book_price_field);
    if (!price_field || !is_protocol_identifier(*price_field)) {
        return config_failure(environment,
                              ConfigError{price_field ? ConfigErrorKind::INVALID_VALUE
                                                      : ConfigErrorKind::MISSING,
                                          std::string{key_condor_book_price_field}});
    }
    const std::pair<std::string*, std::pair<const std::string*, std::string_view>> targets[] = {
        {&plan.orders.session_target, {&*options.session_path, flag_session_path}},
        {&plan.orders.orders_target, {&*options.orders_path, flag_orders_path}},
        {&plan.orders.place_target, {&*options.place_path, flag_place_path}},
        {&plan.orders.cancel_target, {&*options.cancel_path, flag_cancel_path}},
    };
    for (const auto& [out, in] : targets) {
        std::optional<std::string> target =
            compose_target(rest_config, *options.rest_base_uri, *in.first);
        if (!target) {
            return config_failure(
                environment, ConfigError{ConfigErrorKind::INVALID_VALUE, std::string{in.second}});
        }
        *out = std::move(*target);
    }
    plan.orders.session_vocabulary = std::get<DrillRestVocabulary>(std::move(session_vocabulary));
    plan.orders.vocabulary = std::get<StrategyVocabulary>(std::move(vocabulary));
    plan.orders.instrument.lot_size = condor_lot_size;
    plan.orders.instrument.tick_paise = tick;
    plan.price_field = *price_field;
    plan.tick_paise = tick;
    plan.hedge_cap_paise = options.hedge_cap_paise;
    plan.exit_minute = options.exit_minute;
    plan.stale_limit_s = options.stale_limit_s;
    plan.ltp_file = *options.ltp_file;
    plan.state_file = *options.state_file;
    plan.tag_seed = environment.order_tag_seed();
    plan.kill_file = kill_file;
    {
        const std::string action = source.get(key_stale_action).value_or(std::string{"EXIT"});
        if (action != "EXIT" && action != "ALERT") {
            return config_failure(environment, ConfigError{ConfigErrorKind::INVALID_VALUE,
                                                           std::string{key_stale_action}});
        }
        plan.stale_alert_only = action == "ALERT";
        const std::string backup = source.get(key_ltp_backup_file).value_or(std::string{});
        if (!backup.empty() && !is_valid_condor_file_path(backup)) {
            return config_failure(environment, ConfigError{ConfigErrorKind::INVALID_VALUE,
                                                           std::string{key_ltp_backup_file}});
        }
        plan.ltp_backup_file = backup;
    }
    {
        const std::optional<std::chrono::milliseconds> resolve = load_uncertain_resolve(source);
        if (!resolve) {
            return config_failure(environment, ConfigError{ConfigErrorKind::INVALID_VALUE,
                                                           std::string{key_uncertain_resolve_ms}});
        }
        plan.uncertain_resolve = *resolve;
        plan.short_reprice_tries = options.short_reprice_tries;
        plan.short_max_slip_paise = options.short_max_slip_paise;
    }
    trend_plan.run_kill_file = run_kill_file;
    if (!make_canary_tag(plan.orders.vocabulary.order.tag_prefix, plan.tag_seed)) {
        return config_failure(environment, ConfigError{ConfigErrorKind::INVALID_VALUE,
                                                       std::string{"LT_STRATEGY_TAG_PREFIX"}});
    }
    {
        std::string line = "trend config";
        append_field(line, "uncertain_resolve_ms",
                     static_cast<std::uint64_t>(plan.uncertain_resolve.count()));
        append_field(line, "short_reprice_tries", static_cast<std::uint64_t>(plan.short_reprice_tries));
        append_field(line, "short_max_slip_paise", plan.short_max_slip_paise);
        append_field(line, "run_kill_file", run_kill_file.empty() ? "NONE" : "SET");
        environment.out(line);
    }

    auto rest_taken = environment.take_rest_credentials();
    if (const auto* f = std::get_if<DrillCredentialFailure>(&rest_taken)) {
        std::string line = refusal("credential_error", to_string(f->kind));
        append_field(line, "variable", f->variable);
        environment.err(line);
        return condor_exit_setup_failed;
    }
    const DrillRestCredentials credentials = std::get<DrillRestCredentials>(std::move(rest_taken));
    auto made_rest = environment.make_rest_transport(rest_config);
    if (const auto* e = std::get_if<StartupError>(&made_rest)) {
        std::string line = refusal("startup_error", to_string(e->kind));
        append_field(line, "os_error", static_cast<std::uint64_t>(e->os_error));
        environment.err(line);
        return condor_exit_setup_failed;
    }
    const std::unique_ptr<HttpTransportPort> rest =
        std::get<std::unique_ptr<HttpTransportPort>>(std::move(made_rest));

    CondorOutcome outcome = CondorOutcome::MANUAL_ACTION_REQUIRED;
    std::int64_t realised = 0;
    try {
        TrendingFlyRun run{trend_plan, *rest, credentials, environment};
        outcome = run.run();
        realised = run.realised();
    } catch (...) {
        environment.err("trend error=OUT_OF_MEMORY");
        // Orders may already exist: the operator checks the terminal.
        outcome = CondorOutcome::MANUAL_ACTION_REQUIRED;
    }
    const int code = outcome == CondorOutcome::PASS   ? condor_exit_pass
                     : outcome == CondorOutcome::FAIL ? condor_exit_failed
                                                      : condor_exit_manual_action;
    std::string summary = "trend summary";
    append_field(summary, "outcome", to_string(outcome));
    append_signed(summary, "realised_paise", realised);
    environment.out(summary);
    if (code == condor_exit_manual_action) {
        environment.err("trend MANUAL_ACTION_REQUIRED: check every leg and any working order "
                        "on the dealer terminal now; the state file lists the legs");
    }
    return code;
}

}  // namespace

int run_trend_cli(std::span<const std::string_view> args, CondorEnvironment& environment) noexcept
{
    try {
        return run_cli(args, environment);
    } catch (...) {
        environment.err("trend refused: error=OUT_OF_MEMORY");
        return condor_exit_setup_failed;
    }
}

}  // namespace live_transport
