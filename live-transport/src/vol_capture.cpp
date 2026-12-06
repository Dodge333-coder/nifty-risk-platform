#include <live_transport/vol_capture.hpp>

#include <algorithm>
#include <array>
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
constexpr std::string_view operation_session = "capture_session";
constexpr std::string_view operation_place = "capture_place";
constexpr std::string_view operation_book = "capture_book";
constexpr std::string_view operation_cancel = "capture_cancel";

constexpr std::size_t hedge_leg = 0;
constexpr std::size_t short_leg = 1;
constexpr std::size_t capture_leg_count = 2;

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

std::int64_t signed_value(std::uint64_t a, std::uint64_t b, std::uint64_t qty) noexcept
{
    return (static_cast<std::int64_t>(a) - static_cast<std::int64_t>(b)) *
           static_cast<std::int64_t>(qty);
}

std::optional<std::uint64_t> parse_small(std::string_view text, std::size_t max_digits) noexcept
{
    if (text.empty() || text.size() > max_digits) {
        return std::nullopt;
    }
    std::uint64_t value = 0;
    for (const char c : text) {
        if (c < '0' || c > '9') {
            return std::nullopt;
        }
        value = value * 10 + static_cast<std::uint64_t>(c - '0');
    }
    return value;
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

// productType:<value> as one whole entry of the comma-separated static strings.
bool static_strings_carry_product(std::string_view list, std::string_view product)
{
    const std::string wanted = "productType:" + std::string{product};
    std::size_t start = 0;
    while (start <= list.size()) {
        const std::size_t comma = list.find(',', start);
        const std::string_view item =
            list.substr(start, comma == std::string_view::npos ? std::string_view::npos
                                                                : comma - start);
        if (item == wanted) {
            return true;
        }
        if (comma == std::string_view::npos) {
            break;
        }
        start = comma + 1;
    }
    return false;
}

}  // namespace

// ---------------------------------------------------------------------------
// Pure functions
// ---------------------------------------------------------------------------

std::string_view to_string(CaptureSide v) noexcept
{
    switch (v) {
    case CaptureSide::CALL:
        return "CALL";
    case CaptureSide::PUT:
        return "PUT";
    }
    return "INVALID";
}

std::uint64_t capture_short_strike(std::uint64_t atm_paise, CaptureSide side,
                                   std::uint64_t steps) noexcept
{
    const std::uint64_t offset = condor_strike_step_paise * steps;
    return side == CaptureSide::CALL ? atm_paise + offset : atm_paise - offset;
}

std::uint64_t capture_stop_paise(std::uint64_t fill_paise, std::uint64_t sl_paise) noexcept
{
    return fill_paise + sl_paise;
}

std::uint64_t capture_sl_from_percent(std::uint64_t fill_paise, std::uint64_t percent,
                                      std::uint64_t tick) noexcept
{
    const std::uint64_t raw = (fill_paise * percent + 99) / 100;
    return condor_round_up(std::max(raw, tick), tick);
}

std::uint64_t capture_buyback_limit(std::uint64_t ltp_paise, std::uint64_t fill_paise,
                                    std::uint64_t sl_paise, std::uint32_t attempt,
                                    std::uint64_t tick) noexcept
{
    std::uint64_t base = 0;
    if (attempt == 0) {
        base = std::min(ltp_paise + condor_first_chase_add_paise,
                        fill_paise + sl_paise + capture_first_chase_extra_paise);
    } else {
        base = ltp_paise + condor_next_chase_add_paise;
    }
    return std::min(condor_round_up(std::max(base, tick), tick), condor_max_price_paise);
}

// ---------------------------------------------------------------------------
// Command line
// ---------------------------------------------------------------------------

std::variant<CaptureOptions, DrillArgFailure>
parse_capture_arguments(std::span<const std::string_view> args) noexcept
{
    try {
        CaptureOptions o;
        bool execute = false;
        std::vector<std::string_view> seen;
        std::vector<std::string_view> forwarded;
        std::vector<std::size_t> origin;
        for (std::size_t i = 0; i < args.size(); ++i) {
            const std::string_view arg = args[i];
            const std::size_t eq = arg.find('=');
            const std::string_view name = arg.substr(0, eq);
            const std::string_view value =
                eq == std::string_view::npos ? std::string_view{} : arg.substr(eq + 1);
            const auto fail = [&](DrillArgError kind, std::string_view flag) {
                return DrillArgFailure{kind, i, flag};
            };
            if (name == flag_execute_condor) {
                return fail(DrillArgError::UNKNOWN_ARGUMENT, {});
            }
            constexpr std::string_view own[] = {flag_execute_capture, flag_side, flag_lots,
                                                flag_otm_steps, flag_sl_points,
                                                flag_sl_percent, flag_product_type,
                                                flag_expiry_rank};
            const auto known = std::find(std::begin(own), std::end(own), name);
            if (known == std::end(own)) {
                forwarded.push_back(arg);
                origin.push_back(i);
                continue;
            }
            const std::string_view flag = *known;
            if (std::find(seen.begin(), seen.end(), flag) != seen.end()) {
                return fail(DrillArgError::DUPLICATE, flag);
            }
            seen.push_back(flag);
            if (flag == flag_execute_capture) {
                if (eq != std::string_view::npos) {
                    return fail(DrillArgError::MALFORMED, flag);
                }
                execute = true;
                continue;
            }
            if (eq == std::string_view::npos) {
                return fail(DrillArgError::MALFORMED, flag);
            }
            if (flag == flag_side) {
                if (value == "CALL") {
                    o.side = CaptureSide::CALL;
                } else if (value == "PUT") {
                    o.side = CaptureSide::PUT;
                } else {
                    return fail(DrillArgError::INVALID_VALUE, flag);
                }
            } else if (flag == flag_lots) {
                const auto lots = parse_small(value, 2);
                if (!lots || *lots == 0 || *lots > capture_max_lots) {
                    return fail(DrillArgError::INVALID_VALUE, flag);
                }
                o.lots = *lots;
            } else if (flag == flag_otm_steps) {
                const auto steps = parse_small(value, 1);
                if (!steps || *steps > capture_max_otm_steps) {
                    return fail(DrillArgError::INVALID_VALUE, flag);
                }
                o.otm_steps = *steps;
            } else if (flag == flag_sl_points) {
                const auto sl = parse_rupees_paise(value);
                if (!sl || *sl < capture_min_sl_paise || *sl > capture_max_sl_paise) {
                    return fail(DrillArgError::INVALID_VALUE, flag);
                }
                o.sl_paise = *sl;
            } else if (flag == flag_sl_percent) {
                const auto pct = parse_small(value, 3);
                if (!pct || *pct < capture_min_sl_percent || *pct > capture_max_sl_percent) {
                    return fail(DrillArgError::INVALID_VALUE, flag);
                }
                o.sl_percent = *pct;
            } else if (flag == flag_expiry_rank) {
                const auto rank = parse_small(value, 1);
                if (!rank || *rank > capture_max_expiry_rank) {
                    return fail(DrillArgError::INVALID_VALUE, flag);
                }
                o.expiry_rank = *rank;
            } else {  // flag_product_type: NRML only.
                if (value != capture_product_nrml) {
                    return fail(DrillArgError::INVALID_VALUE, flag);
                }
                o.product_type = std::string{value};
            }
        }
        if (o.sl_percent != 0 &&
            std::find(seen.begin(), seen.end(), flag_sl_points) != seen.end()) {
            return DrillArgFailure{DrillArgError::INVALID_VALUE, args.size(), flag_sl_percent};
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
                failure.flag = flag_execute_capture;
            }
            return failure;
        }
        o.base = std::get<CondorOptions>(std::move(parsed));
        if (!o.side) {
            return DrillArgFailure{DrillArgError::INCOMPLETE, args.size(), flag_side};
        }
        return o;
    } catch (...) {
        return DrillArgFailure{DrillArgError::OUT_OF_MEMORY, args.size(), {}};
    }
}

std::string_view capture_usage() noexcept
{
    return "usage: live_vol_capture --side=CALL|PUT (--dry-run | --execute-capture --auth-id=<id> "
           "--rest-base-uri=<https uri> --session-path=<p> --orders-path=<p> --place-path=<p> "
           "--cancel-path=<p>) --tick-size=<rupees> --dhan-master=<file> --xts-master=<file> "
           "--spot-file=<health.json> --ltp-file=<ltp_snapshot.json> --state-file=<file> "
           "[--lots=<1-5, default 1>] [--otm-steps=<0-5, default 1; 0 = ATM>] "
           "[--sl-points=<rupees, default 20> | --sl-percent=<10-200 % of the fill>] "
           "[--product-type=NRML] [--expiry-rank=<0 nearest (default) | 1 next>] "
           "[--hedge-ce-strike=<points>] [--hedge-pe-strike=<points>] "
           "[--hedge-distance=<points, default 1000>] [--hedge-max-price=<rupees, default 5.00>] "
           "[--exit-time=<HH:MM, default 15:00>] [--stale-limit-s=<s, default 60>] "
           "[--short-reprice-tries=<0..5, default 3>] [--short-max-slip=<rupees 0..20, default 3.00>] "
           "[--LT_STRATEGY_UNCERTAIN_RESOLVE_MS=<5000..60000, default 20000>] "
           "[--LT_KEY=value ...]";
}

// ---------------------------------------------------------------------------
// Run
// ---------------------------------------------------------------------------

struct CapturePlan {
    CondorPlan base;  // legs[0..1] used: hedge, short.
    CaptureSide side{CaptureSide::CALL};
    std::uint64_t quantity{0};
    std::uint64_t sl_paise{0};
    std::uint64_t sl_percent{0};  // Not 0: sl = this % of the short fill.
};

// The state of one run. In namespace live_transport (not an anonymous one)
// because CredentialAccess names it as a friend.
class VolCaptureRun {
  public:
    VolCaptureRun(const CapturePlan& plan, HttpTransportPort& rest,
                  const DrillRestCredentials& credentials, CaptureEnvironment& environment)
        : plan_{plan.base}, quantity_{plan.quantity}, sl_{plan.sl_paise},
          sl_percent_{plan.sl_percent}, rest_{rest},
          credentials_{credentials}, env_{environment}, clock_{environment.clock()},
          legs_{plan.base.legs[0], plan.base.legs[1]}, order_plan_{plan.base.orders}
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

    bool enter();
    bool buy_back();
    bool sell_hedge();
    bool close();
    bool hold();

    [[nodiscard]] bool flat() const noexcept;
    void persist(CondorPhase phase);
    void log(std::string line);
    void log_leg_event(std::string_view event, std::size_t leg);

    const CondorPlan& plan_;
    const std::uint64_t quantity_;
    std::uint64_t sl_;  // Set from the fill when sl_percent_ is not 0.
    const std::uint64_t sl_percent_;
    HttpTransportPort& rest_;
    const DrillRestCredentials& credentials_;
    CaptureEnvironment& env_;
    DrillClock& clock_;
    std::array<CondorLeg, capture_leg_count> legs_;
    StrategyPlan order_plan_;
    std::optional<Credential> token_;
    std::array<std::optional<std::uint64_t>, capture_leg_count> ltp_{};
    std::chrono::steady_clock::time_point last_fresh_{};
    bool on_backup_{false};      // Quotes now come from the backup file.
    bool stale_alerted_{false};  // FEED_STALE alert logged, not yet restored.
    std::uint64_t tag_counter_{0};
    std::int64_t realised_{0};
    CondorOutcome outcome_{CondorOutcome::FAIL};
};

void VolCaptureRun::log(std::string line)
{
    env_.out(line);
}

void VolCaptureRun::log_leg_event(std::string_view event, std::size_t leg)
{
    std::string line = "capture";
    append_field(line, "event", event);
    append_field(line, "leg", to_string(legs_[leg].role));
    append_field(line, "open_qty", legs_[leg].open_qty);
    log(std::move(line));
}

void VolCaptureRun::persist(CondorPhase phase)
{
    try {
        const std::string text = render_condor_state(phase, legs_, env_.utc_now_ns());
        if (!env_.write_file_atomic(plan_.state_file, text)) {
            env_.err("capture state_error=WRITE_FAILED");
        }
    } catch (...) {
        env_.err("capture state_error=OUT_OF_MEMORY");
    }
}

bool VolCaptureRun::flat() const noexcept
{
    return legs_[hedge_leg].open_qty == 0 && legs_[short_leg].open_qty == 0;
}

HttpResult VolCaptureRun::send(HttpRequest& request)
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

bool VolCaptureRun::login()
{
    HttpRequest request{
        std::string{operation_session}, HttpMethod::POST, plan_.orders.session_target, {}, {}};
    std::optional<SecretString> body =
        HandshakeDrill::compose_session_body(plan_.orders.session_vocabulary, credentials_);
    if (!body) {
        log("capture step=SESSION result=FAIL error=REQUEST_COMPOSITION_FAILED");
        return false;
    }
    request.headers.push_back(HttpHeader{"Content-Type", "application/json"});
    request.body.reserve(body->view().size());
    request.body.append(body->view());
    HttpResult result = rest_.send(request);
    secure_wipe(request.body);
    std::string line = "capture step=SESSION";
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

std::optional<std::string> VolCaptureRun::next_tag()
{
    return make_canary_tag(plan_.orders.vocabulary.order.tag_prefix,
                           plan_.tag_seed + tag_counter_++);
}

VolCaptureRun::Execution VolCaptureRun::place(const OrderSpec& spec)
{
    Execution e;
    const CanaryVocabulary& v = plan_.orders.vocabulary.order;
    std::string line = "capture event=PLACE";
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

bool VolCaptureRun::read_book(std::vector<Execution>& executions)
{
    HttpRequest request{
        std::string{operation_book}, HttpMethod::GET, plan_.orders.orders_target, {}, {}};
    HttpResult result = send(request);
    bool ok = result.has_response() && result.response().status == http_ok;
    if (!ok) {
        // LIVE-TR-017: a failed read changes nothing; the last good read stands.
        std::string line = "capture event=BOOK_READ result=FAIL";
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

bool VolCaptureRun::settled(const Execution& e, const OrderSpec& spec)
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

void VolCaptureRun::cancel(Execution& e)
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
    std::string line = "capture event=CANCEL";
    if (result.has_response()) {
        append_field(line, "http_status", static_cast<std::uint64_t>(result.response().status));
    } else {
        append_field(line, "error", to_string(result.failure()));
    }
    wipe_response(result);
    log(std::move(line));
}

std::vector<VolCaptureRun::Execution> VolCaptureRun::execute(std::span<const OrderSpec> specs,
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
        std::string line = "capture event=ORDER";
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
void VolCaptureRun::resolve_uncertain(std::span<const OrderSpec> specs,
                                      std::vector<Execution>& executions)
{
    const auto report = [&](std::size_t i, std::string_view result,
                            std::optional<std::uint32_t> reads = std::nullopt) {
        const Execution& e = executions[i];
        std::string line = "capture event=UNCERTAIN_RESOLVED";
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
            std::string line = "capture event=UNCERTAIN_RESOLVE";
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

bool VolCaptureRun::refresh_quotes()
{
    // The primary (Dhan) first; the backup (XTS market data) only while it is stale.
    if (refresh_quotes_from(plan_.ltp_file)) {
        if (on_backup_) {
            on_backup_ = false;
            log("capture event=FEED_PRIMARY");
        }
        return true;
    }
    if (plan_.ltp_backup_file.empty() || !refresh_quotes_from(plan_.ltp_backup_file)) {
        return false;
    }
    if (!on_backup_) {
        on_backup_ = true;
        log("capture event=FEED_BACKUP");
    }
    return true;
}

bool VolCaptureRun::refresh_quotes_from(const std::string& file)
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
    for (std::size_t i = 0; i < capture_leg_count; ++i) {
        const auto found = snapshot->ltp_paise.find(legs_[i].instrument.dhan_security_id);
        if (found != snapshot->ltp_paise.end()) {
            ltp_[i] = found->second;
        }
    }
    last_fresh_ = clock_.now();
    return true;
}

bool VolCaptureRun::buy_back()
{
    CondorLeg& l = legs_[short_leg];
    for (std::uint32_t attempt = 0; attempt < condor_max_buyback_attempts && l.open_qty > 0;
         ++attempt) {
        refresh_quotes();
        const std::uint64_t reference = ltp_[short_leg].value_or(l.entry_paise);
        const OrderSpec spec{short_leg, true, l.open_qty,
                             capture_buyback_limit(reference, l.entry_paise, sl_, attempt,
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
    log_leg_event(l.open_qty == 0 ? "CLOSED" : "NOT_CLOSED", short_leg);
    return l.open_qty == 0;
}

bool VolCaptureRun::sell_hedge()
{
    CondorLeg& l = legs_[hedge_leg];
    for (std::uint32_t attempt = 0; attempt < condor_max_hedge_exit_attempts && l.open_qty > 0;
         ++attempt) {
        refresh_quotes();
        const OrderSpec spec{hedge_leg, false, l.open_qty,
                             condor_hedge_exit_limit(ltp_[hedge_leg], attempt, plan_.tick_paise)};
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
    log_leg_event(l.open_qty == 0 ? "CLOSED" : "NOT_CLOSED", hedge_leg);
    return l.open_qty == 0;
}

// The short first, then the hedge: the hedge is never sold while the short is
// open.
bool VolCaptureRun::close()
{
    if (legs_[short_leg].open_qty > 0 && !buy_back()) {
        return false;
    }
    if (legs_[hedge_leg].open_qty > 0 && !sell_hedge()) {
        return false;
    }
    return true;
}

bool VolCaptureRun::enter()
{
    persist(CondorPhase::ENTERING);
    if (!refresh_quotes() || !ltp_[short_leg]) {
        log("capture step=ENTRY result=FAIL error=QUOTE_UNAVAILABLE");
        outcome_ = CondorOutcome::FAIL;
        return false;
    }

    // Hedge first (RMS order).
    {
        const OrderSpec spec{hedge_leg, true, quantity_,
                             condor_hedge_entry_limit(ltp_[hedge_leg], plan_.hedge_cap_paise,
                                                      plan_.tick_paise)};
        const std::vector<Execution> done = execute(std::span{&spec, 1}, condor_fill_window);
        CondorLeg& l = legs_[hedge_leg];
        // An uncertain order counts as fully open in the state file.
        l.open_qty = done[0].certain ? done[0].filled : quantity_;
        l.entry_paise = done[0].average_paise.value_or(spec.limit_paise);
        persist(CondorPhase::ENTERING);
        if (!done[0].certain) {
            log("capture step=HEDGE result=FAIL error=ORDER_UNCERTAIN");
            outcome_ = CondorOutcome::MANUAL_ACTION_REQUIRED;
            return false;
        }
        if (done[0].filled != quantity_) {
            log("capture step=HEDGE result=FAIL error=NOT_FILLED");
            if (flat()) {
                outcome_ = CondorOutcome::FAIL;
                return false;
            }
            close();
            outcome_ = CondorOutcome::MANUAL_ACTION_REQUIRED;
            return false;
        }
        log("capture step=HEDGE result=PASS");
    }

    // Short, with a fresh quote.
    if (!refresh_quotes() || !ltp_[short_leg]) {
        log("capture step=SHORT result=FAIL error=QUOTE_STALE");
        close();
        outcome_ = CondorOutcome::MANUAL_ACTION_REQUIRED;
        return false;
    }
    // LIVE-TR-017: the part not filled in the fill window (cancelled and
    // confirmed by execute()) is re-placed at a fresh limit from the current
    // LTP, up to plan_.short_reprice_tries times, while the new limit +
    // short_max_slip is at or above the first limit. Fills across tries are
    // summed; the entry is their quantity-weighted average (rounded down).
    CondorLeg& l = legs_[short_leg];
    std::uint64_t first_limit = 0;
    std::uint64_t filled = 0;
    std::uint64_t notional = 0;  // Sum of fill qty x price (paise).
    std::uint64_t unknown = 0;   // Qty of an uncertain order.
    bool certain = true;
    for (std::uint32_t round = 0; round <= plan_.short_reprice_tries; ++round) {
        if (round > 0 && !refresh_quotes()) {
            log("capture event=REPRICE result=STOP error=QUOTE_STALE");
            break;
        }
        const std::uint64_t remaining = quantity_ - filled;
        // The entry checked the short's quote; a quote is never cleared.
        const std::uint64_t limit =
            condor_short_entry_limit(ltp_[short_leg].value_or(0), plan_.tick_paise);
        if (round == 0) {
            first_limit = limit;
        } else {
            std::string line = "capture event=REPRICE";
            append_field(line, "leg", to_string(l.role));
            append_field(line, "attempt", static_cast<std::uint64_t>(round));
            append_field(line, "qty", remaining);
            append_field(line, "limit_paise", limit);
            append_field(line, "first_limit_paise", first_limit);
            const bool allowed =
                condor_reprice_allowed(first_limit, limit, plan_.short_max_slip_paise);
            if (!allowed) {
                append_field(line, "result", "STOP");
                append_field(line, "error", "BEYOND_MAX_SLIP");
            }
            log(std::move(line));
            if (!allowed) {
                break;
            }
        }
        const OrderSpec spec{short_leg, false, remaining, limit};
        const std::vector<Execution> done = execute(std::span{&spec, 1}, condor_fill_window);
        // A SELL limit fills at or above its limit: the limit is a safe basis
        // when the book gives no (or a zero) average price.
        const bool priced = done[0].average_paise && *done[0].average_paise > 0;
        if (!done[0].average_paise) {
            log("capture event=PRICE_FALLBACK leg=" + std::string{to_string(l.role)});
        }
        if (!done[0].certain) {
            certain = false;
            unknown = remaining;  // Counts as fully open.
        } else {
            const std::uint64_t got = std::min(done[0].filled, remaining);
            filled += got;
            notional += got * (priced ? *done[0].average_paise : limit);
        }
        l.open_qty = filled + unknown;
        l.entry_paise = filled > 0 ? notional / filled : first_limit;
        if (sl_percent_ != 0) {
            sl_ = capture_sl_from_percent(l.entry_paise, sl_percent_, plan_.tick_paise);
        }
        l.stop_paise = capture_stop_paise(l.entry_paise, sl_);
        persist(CondorPhase::ENTERING);
        if (!certain || filled == quantity_) {
            break;
        }
    }
    if (!certain) {
        log("capture step=SHORT result=FAIL error=ORDER_UNCERTAIN");
        outcome_ = CondorOutcome::MANUAL_ACTION_REQUIRED;
        return false;
    }
    if (filled != quantity_) {
        log("capture step=SHORT result=FAIL error=NOT_FILLED");
        close();
        outcome_ = CondorOutcome::MANUAL_ACTION_REQUIRED;
        return false;
    }
    std::string line = "capture step=SHORT result=PASS";
    append_field(line, "leg", to_string(l.role));
    append_field(line, "qty", l.open_qty);
    append_field(line, "entry_paise", l.entry_paise);
    append_field(line, "stop_paise", l.stop_paise);
    log(std::move(line));
    persist(CondorPhase::OPEN);
    return true;
}

bool VolCaptureRun::hold()
{
    const milliseconds poll = plan_.orders.vocabulary.order.poll_interval;
    const auto stale_limit = std::chrono::seconds{plan_.stale_limit_s};
    for (;;) {
        if (flat()) {
            return true;
        }
        clock_.sleep_for(poll);
        const std::optional<std::uint32_t> minute = env_.local_minute();
        if (!minute || *minute >= plan_.exit_minute) {
            log(minute ? "capture event=TIME_EXIT"
                       : "capture event=TIME_EXIT error=CLOCK_UNAVAILABLE");
            return close();
        }
        if (env_.operator_exit_requested()) {
            log("capture event=OPERATOR_EXIT");
            return close();
        }
        if (kill_switch_active(env_, plan_.kill_file)) {
            log("capture event=KILL_SWITCH");
            return close();
        }
        if (kill_switch_active(env_, plan_.run_kill_file)) {
            log("capture event=RUN_KILL");
            return close();
        }
        const bool quotes_fresh = refresh_quotes();
        if (!quotes_fresh && clock_.now() - last_fresh_ > stale_limit) {
            if (!plan_.stale_alert_only) {
                log("capture event=FEED_STALE");
                return close();
            }
            if (!stale_alerted_) {
                stale_alerted_ = true;
                log("capture event=FEED_STALE action=ALERT_ONLY stop_loss=BLIND close=MANUAL");
            }
        } else if (quotes_fresh && stale_alerted_) {
            stale_alerted_ = false;
            log("capture event=FEED_RESTORED");
        }
        const CondorLeg& s = legs_[short_leg];
        const std::optional<std::uint64_t> price = ltp_[short_leg];
        if (s.open_qty > 0 && price && *price >= s.stop_paise) {
            std::string line = "capture event=STOP_LOSS";
            append_field(line, "leg", to_string(s.role));
            append_field(line, "ltp_paise", *price);
            append_field(line, "stop_paise", s.stop_paise);
            log(std::move(line));
            return close();
        }
    }
}

CondorOutcome VolCaptureRun::run()
{
    if (!login()) {
        return CondorOutcome::FAIL;
    }
    if (!enter()) {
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
    std::string line = "capture refused:";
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

int run_cli(std::span<const std::string_view> args, CaptureEnvironment& environment)
{
    auto parsed = parse_capture_arguments(args);
    if (const auto* failure = std::get_if<DrillArgFailure>(&parsed)) {
        std::string line = refusal("argument_error", to_string(failure->kind));
        if (failure->argument < args.size()) {
            append_field(line, "argument", static_cast<std::uint64_t>(failure->argument + 1));
        }
        if (!failure->flag.empty()) {
            append_field(line, "flag", failure->flag);
        }
        environment.err(line);
        environment.err(capture_usage());
        return condor_exit_refused;
    }
    const CaptureOptions& capture = std::get<CaptureOptions>(parsed);
    const CondorOptions& options = capture.base;
    const CaptureSide side = *capture.side;
    const bool call = side == CaptureSide::CALL;
    const std::uint64_t quantity = capture.lots * condor_lot_size;
    if (const auto refused = check_condor_guard(options)) {
        environment.err(refusal("guard", to_string(*refused)));
        environment.err(capture_usage());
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
                environment.err("capture: the state file shows a run that did not end flat; "
                                "check the dealer terminal, then remove or reset the state file");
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
    const OptionType type = call ? OptionType::CALL : OptionType::PUT;
    const std::optional<std::string> expiry =
        capture.expiry_rank == 0
            ? mapper.nearest_expiry(underlying, type, *date)
            : mapper.ranked_expiry(underlying, type, *date,
                                   static_cast<std::size_t>(capture.expiry_rank));
    if (!expiry) {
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
    const std::optional<std::uint64_t> atm{atm_choice.strike_paise};

    // OTM+n short; the hedge beyond it, inside the distance envelope from ATM.
    const std::uint64_t short_strike = capture_short_strike(*atm, side, capture.otm_steps);
    const std::optional<std::uint64_t> given =
        call ? options.hedge_ce_strike_paise : options.hedge_pe_strike_paise;
    const std::uint64_t hedge_strike =
        given.value_or(call ? *atm + options.hedge_distance_paise
                            : *atm - options.hedge_distance_paise);
    const bool beyond = call ? hedge_strike >= short_strike + capture_min_hedge_gap_paise
                             : hedge_strike + capture_min_hedge_gap_paise <= short_strike;
    const std::uint64_t distance = call ? hedge_strike - *atm : *atm - hedge_strike;
    if (!beyond || distance < condor_min_hedge_distance_paise ||
        distance > condor_max_hedge_distance_paise) {
        environment.err(refusal("argument_error", "HEDGE_STRIKE_OUT_OF_RANGE"));
        return condor_exit_setup_failed;
    }

    CapturePlan capture_plan;
    capture_plan.side = side;
    capture_plan.quantity = quantity;
    capture_plan.sl_paise = capture.sl_paise;
    capture_plan.sl_percent = capture.sl_percent;
    CondorPlan& plan = capture_plan.base;
    const struct {
        std::size_t index;
        CondorLegRole role;
        std::uint64_t strike;
    } wanted[] = {
        {hedge_leg, call ? CondorLegRole::HEDGE_CE : CondorLegRole::HEDGE_PE, hedge_strike},
        {short_leg, call ? CondorLegRole::SHORT_CE : CondorLegRole::SHORT_PE, short_strike},
    };
    for (const auto& w : wanted) {
        const std::optional<MappedInstrument> m =
            mapper.resolve(OptionContractKey{underlying, *expiry, w.strike, type});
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
        CondorLeg& leg = plan.legs[w.index];
        leg.role = w.role;
        leg.instrument = *m;
    }

    const std::uint64_t now_ns = environment.utc_now_ns();
    const std::uint64_t age_s =
        now_ns > snapshot->written_utc_ns ? (now_ns - snapshot->written_utc_ns) / 1000000000ULL : 0;

    // Product type: the order's static strings must carry it.
    const std::optional<std::string> statics = source.get(key_place_static_strings);
    const bool product_ok =
        statics && static_strings_carry_product(*statics, capture.product_type);

    std::string head = "capture plan";
    append_field(head, "strategy", call ? "4_CALL_VOL_CAPTURE" : "5_PUT_VOL_CAPTURE");
    append_field(head, "side", to_string(side));
    append_field(head, "run", options.dry_run ? "DRY_RUN" : "LIVE");
    append_field(head, "expiry", *expiry);
    append_field(head, "expiry_rank", capture.expiry_rank);
    append_field(head, "spot_paise", *spot);
    append_field(head, "atm_paise", *atm);
    append_field(head, "atm_method", atm_choice.from_prices ? "MIN_CE_PE_GAP" : "SPOT_ROUNDED");
    append_field(head, "spot_atm_paise", *spot_atm);
    if (atm_choice.synthetic_future_paise) {
        append_field(head, "synthetic_future_paise",
                     std::string_view{std::to_string(*atm_choice.synthetic_future_paise)});
    }
    append_field(head, "qty", quantity);
    append_field(head, "lots", capture.lots);
    if (capture.sl_percent != 0) {
        append_field(head, "sl_percent", capture.sl_percent);
    } else {
        append_field(head, "sl_points_paise", capture.sl_paise);
    }
    append_field(head, "product", capture.product_type);
    append_field(head, "product_in_orders", product_ok ? "YES" : "NO");
    append_field(head, "snapshot_age_s", age_s);
    append_field(head, "exit_minute", static_cast<std::uint64_t>(options.exit_minute));
    append_field(head, "short_reprice_tries", static_cast<std::uint64_t>(options.short_reprice_tries));
    append_field(head, "short_max_slip_paise", options.short_max_slip_paise);
    environment.out(head);
    std::array<std::optional<std::uint64_t>, capture_leg_count> quotes{};
    for (std::size_t i = 0; i < capture_leg_count; ++i) {
        const CondorLeg& leg = plan.legs[i];
        const auto found = snapshot->ltp_paise.find(leg.instrument.dhan_security_id);
        if (found != snapshot->ltp_paise.end()) {
            quotes[i] = found->second;
        }
        std::string line = "capture plan";
        append_field(line, "leg", to_string(leg.role));
        append_field(line, "strike_paise", leg.instrument.key.strike_paise);
        append_field(line, "qty", quantity);
        append_field(line, "ltp_paise",
                     quotes[i] ? std::string_view{std::to_string(*quotes[i])}
                               : std::string_view{"NONE"});
        if (i == short_leg) {
            append_field(line, "side", "SELL");
            if (quotes[i]) {
                const std::uint64_t limit = condor_short_entry_limit(*quotes[i], tick);
                append_field(line, "limit_paise", limit);
                append_field(line, "stop_if_filled_at_limit_paise",
                             capture_stop_paise(
                                 limit, capture.sl_percent != 0
                                            ? capture_sl_from_percent(limit, capture.sl_percent, tick)
                                            : capture.sl_paise));
            }
        } else {
            append_field(line, "side", "BUY");
            append_field(line, "limit_paise",
                         condor_hedge_entry_limit(quotes[i], options.hedge_cap_paise, tick));
        }
        environment.out(line);
    }
    const bool short_quoted = quotes[short_leg].has_value();
    const bool fresh = age_s <= options.stale_limit_s;
    if (options.dry_run) {
        std::string line = "capture dry_run=COMPLETE orders=NONE";
        append_field(line, "short_quoted", short_quoted ? "YES" : "NO");
        append_field(line, "snapshot_fresh", fresh ? "YES" : "NO");
        environment.out(line);
        return condor_exit_pass;
    }
    if (!product_ok) {
        environment.err(refusal("config_error", "PRODUCT_TYPE_NOT_IN_ORDERS"));
        return condor_exit_setup_failed;
    }
    if (!short_quoted || !fresh) {
        environment.err(refusal("quote_error", !fresh ? "SNAPSHOT_STALE" : "SHORT_QUOTE_MISSING"));
        return condor_exit_setup_failed;
    }
    const std::string kill_file = source.get(key_kill_switch_file).value_or(std::string{});
    if (kill_switch_active(environment, kill_file)) {
        environment.err(refusal("risk_error", "KILL_SWITCH_ACTIVE"));
        environment.err("capture: the account kill switch is active for today; no new entry");
        return condor_exit_refused;
    }
    // LIVE-TR-018: this run's own kill file (the P&L page Exit button).
    const std::string run_kill_file = source.get(key_run_kill_file).value_or(std::string{});
    if (!run_kill_file.empty() && !is_valid_condor_file_path(run_kill_file)) {
        return config_failure(environment, ConfigError{ConfigErrorKind::INVALID_VALUE,
                                                       std::string{key_run_kill_file}});
    }
    if (kill_switch_active(environment, run_kill_file)) {
        environment.err(refusal("risk_error", "RUN_KILL_ACTIVE"));
        environment.err("capture: the run kill file is active for today; no new entry");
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
    plan.run_kill_file = run_kill_file;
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
    if (!make_canary_tag(plan.orders.vocabulary.order.tag_prefix, plan.tag_seed)) {
        return config_failure(environment, ConfigError{ConfigErrorKind::INVALID_VALUE,
                                                       std::string{"LT_STRATEGY_TAG_PREFIX"}});
    }
    {
        std::string line = "capture config";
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
        VolCaptureRun run{capture_plan, *rest, credentials, environment};
        outcome = run.run();
        realised = run.realised();
    } catch (...) {
        environment.err("capture error=OUT_OF_MEMORY");
        // Orders may already exist: the operator checks the terminal.
        outcome = CondorOutcome::MANUAL_ACTION_REQUIRED;
    }
    const int code = outcome == CondorOutcome::PASS   ? condor_exit_pass
                     : outcome == CondorOutcome::FAIL ? condor_exit_failed
                                                      : condor_exit_manual_action;
    std::string summary = "capture summary";
    append_field(summary, "outcome", to_string(outcome));
    append_signed(summary, "realised_paise", realised);
    environment.out(summary);
    if (code == condor_exit_manual_action) {
        environment.err("capture MANUAL_ACTION_REQUIRED: check both legs and any working order "
                        "on the dealer terminal now; the state file lists the legs");
    }
    return code;
}

}  // namespace

int run_capture_cli(std::span<const std::string_view> args, CaptureEnvironment& environment) noexcept
{
    try {
        return run_cli(args, environment);
    } catch (...) {
        environment.err("capture refused: error=OUT_OF_MEMORY");
        return condor_exit_setup_failed;
    }
}

}  // namespace live_transport
