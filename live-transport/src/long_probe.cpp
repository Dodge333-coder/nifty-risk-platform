// Gateway test probe (include/live_transport/long_probe.hpp). The order
// machinery (login, place, book, cancel, execute, quotes) is the same as the
// vol-capture strategy's (src/vol_capture.cpp), with this run's names.
#include <live_transport/long_probe.hpp>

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
constexpr std::string_view operation_session = "probe_session";
constexpr std::string_view operation_place = "probe_place";
constexpr std::string_view operation_book = "probe_book";
constexpr std::string_view operation_cancel = "probe_cancel";

constexpr std::size_t probe_leg = 0;
constexpr std::size_t capture_leg_count = 1;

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
// Pure functions and arguments
// ---------------------------------------------------------------------------

std::uint64_t probe_strike_paise(std::uint64_t spot_paise, CaptureSide side,
                                 std::uint64_t otm_bp) noexcept
{
    const std::uint64_t scaled = side == CaptureSide::CALL
                                     ? spot_paise * (10000 + otm_bp)
                                     : spot_paise * (10000 - std::min<std::uint64_t>(otm_bp, 9999));
    const std::uint64_t target = (scaled + 5000) / 10000;  // paise, half up
    return (target + condor_strike_step_paise / 2) / condor_strike_step_paise * condor_strike_step_paise;
}

std::variant<ProbeOptions, DrillArgFailure>
parse_probe_arguments(std::span<const std::string_view> args) noexcept
{
    try {
        ProbeOptions o;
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
            constexpr std::string_view own[] = {flag_execute_probe, flag_side, flag_lots, flag_otm_bp,
                                                flag_product_type};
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
            if (flag == flag_execute_probe) {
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
                const auto lots = parse_small(value, 1);
                if (!lots || *lots == 0 || *lots > probe_max_lots) {
                    return fail(DrillArgError::INVALID_VALUE, flag);
                }
                o.lots = *lots;
            } else if (flag == flag_otm_bp) {
                const auto bp = parse_small(value, 4);
                if (!bp || *bp == 0 || *bp > probe_max_otm_bp) {
                    return fail(DrillArgError::INVALID_VALUE, flag);
                }
                o.otm_bp = *bp;
            } else {  // flag_product_type: NRML only.
                if (value != capture_product_nrml) {
                    return fail(DrillArgError::INVALID_VALUE, flag);
                }
                o.product_type = std::string{value};
            }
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
                failure.flag = flag_execute_probe;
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

std::string_view probe_usage() noexcept
{
    return "usage: live_gateway_probe --side=CALL|PUT (--dry-run | --execute-probe --auth-id=<id> "
           "--rest-base-uri=<https uri> --session-path=<p> --orders-path=<p> --place-path=<p> "
           "--cancel-path=<p>) --tick-size=<rupees> --dhan-master=<file> --xts-master=<file> "
           "--spot-file=<health.json> --ltp-file=<ltp_snapshot.json> --state-file=<file> "
           "[--lots=<1-2, default 1>] [--otm-bp=<basis points, default 200>] [--product-type=NRML] "
           "[--exit-time=<HH:MM, default 15:15>] [--stale-limit-s=<s, default 60>] [--LT_KEY=value ...]";
}

// ---------------------------------------------------------------------------
// Run
// ---------------------------------------------------------------------------

// The state of one run. In namespace live_transport (not an anonymous one)
// because CredentialAccess names it as a friend.
class LongProbeRun {
  public:
    LongProbeRun(const CondorPlan& plan, std::uint64_t quantity, HttpTransportPort& rest,
                 const DrillRestCredentials& credentials, CaptureEnvironment& environment)
        : plan_{plan}, quantity_{quantity}, rest_{rest}, credentials_{credentials}, env_{environment},
          clock_{environment.clock()}, legs_{plan.legs[0]}, order_plan_{plan.orders}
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

    enum class Placed : std::uint8_t { OK, REFUSED, NOT_SENT, UNCERTAIN };

    struct Execution {
        std::string tag;
        Placed placed{Placed::NOT_SENT};
        std::optional<CanaryOrderId> order_id;
        std::optional<CanaryBookEntry> entry;
        std::optional<std::uint64_t> average_paise;
        bool cancel_sent{false};
        bool certain{true};
        std::uint64_t filled{0};
    };

    bool login();
    HttpResult send(HttpRequest& request);
    std::optional<std::string> next_tag();
    Execution place(const OrderSpec& spec);
    bool read_book(std::vector<Execution>& executions);
    static bool settled(const Execution& e, const OrderSpec& spec);
    void cancel(Execution& e);
    std::vector<Execution> execute(std::span<const OrderSpec> specs, milliseconds window);
    bool refresh_quotes();

    bool enter();
    bool sell();
    bool hold();

    [[nodiscard]] bool flat() const noexcept;
    void persist(CondorPhase phase);
    void log(std::string line);
    void log_leg_event(std::string_view event, std::size_t leg);

    const CondorPlan& plan_;
    const std::uint64_t quantity_;
    HttpTransportPort& rest_;
    const DrillRestCredentials& credentials_;
    CaptureEnvironment& env_;
    DrillClock& clock_;
    std::array<CondorLeg, capture_leg_count> legs_;
    StrategyPlan order_plan_;
    std::optional<Credential> token_;
    std::array<std::optional<std::uint64_t>, capture_leg_count> ltp_{};
    std::chrono::steady_clock::time_point last_fresh_{};
    std::uint64_t tag_counter_{0};
    std::int64_t realised_{0};
    CondorOutcome outcome_{CondorOutcome::FAIL};
};

void LongProbeRun::log(std::string line)
{
    env_.out(line);
}

void LongProbeRun::log_leg_event(std::string_view event, std::size_t leg)
{
    std::string line = "probe";
    append_field(line, "event", event);
    append_field(line, "leg", to_string(legs_[leg].role));
    append_field(line, "open_qty", legs_[leg].open_qty);
    log(std::move(line));
}

void LongProbeRun::persist(CondorPhase phase)
{
    try {
        const std::string text = render_condor_state(phase, legs_, env_.utc_now_ns());
        if (!env_.write_file_atomic(plan_.state_file, text)) {
            env_.err("probe state_error=WRITE_FAILED");
        }
    } catch (...) {
        env_.err("probe state_error=OUT_OF_MEMORY");
    }
}

bool LongProbeRun::flat() const noexcept
{
    return legs_[probe_leg].open_qty == 0;
}

HttpResult LongProbeRun::send(HttpRequest& request)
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

bool LongProbeRun::login()
{
    HttpRequest request{
        std::string{operation_session}, HttpMethod::POST, plan_.orders.session_target, {}, {}};
    std::optional<SecretString> body =
        HandshakeDrill::compose_session_body(plan_.orders.session_vocabulary, credentials_);
    if (!body) {
        log("probe step=SESSION result=FAIL error=REQUEST_COMPOSITION_FAILED");
        return false;
    }
    request.headers.push_back(HttpHeader{"Content-Type", "application/json"});
    request.body.reserve(body->view().size());
    request.body.append(body->view());
    HttpResult result = rest_.send(request);
    secure_wipe(request.body);
    std::string line = "probe step=SESSION";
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

std::optional<std::string> LongProbeRun::next_tag()
{
    return make_canary_tag(plan_.orders.vocabulary.order.tag_prefix,
                           plan_.tag_seed + tag_counter_++);
}

LongProbeRun::Execution LongProbeRun::place(const OrderSpec& spec)
{
    Execution e;
    const CanaryVocabulary& v = plan_.orders.vocabulary.order;
    std::string line = "probe event=PLACE";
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

bool LongProbeRun::read_book(std::vector<Execution>& executions)
{
    HttpRequest request{
        std::string{operation_book}, HttpMethod::GET, plan_.orders.orders_target, {}, {}};
    HttpResult result = send(request);
    bool ok = result.has_response() && result.response().status == http_ok;
    if (ok) {
        const std::string_view body = result.response().body;
        const auto& path = plan_.orders.session_vocabulary.orders_array_path;
        const CanaryVocabulary& v = plan_.orders.vocabulary.order;
        const std::string fields[] = {v.book_tag_field, plan_.price_field};
        auto rows = read_json_object_rows(body, path, fields);
        for (Execution& e : executions) {
            if (e.placed == Placed::NOT_SENT) {
                continue;
            }
            auto read = read_canary_book(body, path, v, e.tag);
            if (std::holds_alternative<JsonPathError>(read)) {
                ok = false;
                continue;
            }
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

bool LongProbeRun::settled(const Execution& e, const OrderSpec& spec)
{
    if (e.placed == Placed::NOT_SENT) {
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

void LongProbeRun::cancel(Execution& e)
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
    std::string line = "probe event=CANCEL";
    if (result.has_response()) {
        append_field(line, "http_status", static_cast<std::uint64_t>(result.response().status));
    } else {
        append_field(line, "error", to_string(result.failure()));
    }
    wipe_response(result);
    log(std::move(line));
}

std::vector<LongProbeRun::Execution> LongProbeRun::execute(std::span<const OrderSpec> specs,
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
        for (;;) {
            read_book(executions);
            if (all_settled()) {
                return;
            }
            const auto now = clock_.now();
            if (now >= deadline) {
                return;
            }
            const auto remaining = std::chrono::duration_cast<milliseconds>(deadline - now);
            clock_.sleep_for(std::clamp(remaining, milliseconds{1}, poll));
        }
    };
    poll_until(window);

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
        if (e.placed == Placed::NOT_SENT) {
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
        std::string line = "probe event=ORDER";
        append_field(line, "leg", to_string(legs_[spec.leg].role));
        append_field(line, "side", spec.buy ? "BUY" : "SELL");
        append_field(line, "state",
                     e.entry ? to_string(e.entry->state) : std::string_view{"UNREAD"});
        append_field(line, "filled", e.filled);
        if (e.average_paise) {
            append_field(line, "avg_paise", *e.average_paise);
        }
        append_field(line, "certain", e.certain ? "YES" : "NO");
        log(std::move(line));
    }
    return executions;
}

bool LongProbeRun::refresh_quotes()
{
    auto content = read_with_retry(env_, plan_.ltp_file);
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
        content = env_.read_file(plan_.ltp_file);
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


bool LongProbeRun::sell()
{
    CondorLeg& l = legs_[probe_leg];
    for (std::uint32_t attempt = 0; attempt < condor_max_hedge_exit_attempts && l.open_qty > 0;
         ++attempt) {
        refresh_quotes();
        const OrderSpec spec{probe_leg, false, l.open_qty,
                             condor_hedge_exit_limit(ltp_[probe_leg], attempt, plan_.tick_paise)};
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
    log_leg_event(l.open_qty == 0 ? "CLOSED" : "NOT_CLOSED", probe_leg);
    return l.open_qty == 0;
}

bool LongProbeRun::enter()
{
    persist(CondorPhase::ENTERING);
    if (!refresh_quotes() || !ltp_[probe_leg]) {
        log("probe step=ENTRY result=FAIL error=QUOTE_UNAVAILABLE");
        outcome_ = CondorOutcome::FAIL;
        return false;
    }
    const OrderSpec spec{probe_leg, true, quantity_,
                         condor_round_up(*ltp_[probe_leg] + probe_entry_add_paise, plan_.tick_paise)};
    const std::vector<Execution> done = execute(std::span{&spec, 1}, condor_fill_window);
    CondorLeg& l = legs_[probe_leg];
    l.open_qty = done[0].certain ? done[0].filled : quantity_;
    l.entry_paise = done[0].average_paise.value_or(spec.limit_paise);
    persist(CondorPhase::ENTERING);
    if (!done[0].certain) {
        log("probe step=BUY result=FAIL error=ORDER_UNCERTAIN");
        outcome_ = CondorOutcome::MANUAL_ACTION_REQUIRED;
        return false;
    }
    if (done[0].filled != quantity_) {
        log("probe step=BUY result=FAIL error=NOT_FILLED");
        if (flat()) {
            outcome_ = CondorOutcome::FAIL;
            return false;
        }
        sell();
        outcome_ = CondorOutcome::MANUAL_ACTION_REQUIRED;
        return false;
    }
    std::string line = "probe step=BUY result=PASS";
    append_field(line, "leg", to_string(l.role));
    append_field(line, "qty", l.open_qty);
    append_field(line, "entry_paise", l.entry_paise);
    log(std::move(line));
    persist(CondorPhase::OPEN);
    return true;
}

bool LongProbeRun::hold()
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
            log(minute ? "probe event=TIME_EXIT" : "probe event=TIME_EXIT error=CLOCK_UNAVAILABLE");
            return sell();
        }
        if (env_.operator_exit_requested()) {
            log("probe event=OPERATOR_EXIT");
            return sell();
        }
        if (kill_switch_active(env_, plan_.kill_file)) {
            log("probe event=KILL_SWITCH");
            return sell();
        }
        if (!refresh_quotes() && clock_.now() - last_fresh_ > stale_limit) {
            log("probe event=FEED_STALE");
            return sell();
        }
    }
}

CondorOutcome LongProbeRun::run()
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
    std::string line = "probe refused:";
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
    auto parsed = parse_probe_arguments(args);
    if (const auto* failure = std::get_if<DrillArgFailure>(&parsed)) {
        std::string line = refusal("argument_error", to_string(failure->kind));
        if (!failure->flag.empty()) {
            append_field(line, "flag", failure->flag);
        }
        environment.err(line);
        environment.err(probe_usage());
        return condor_exit_refused;
    }
    const ProbeOptions& probe = std::get<ProbeOptions>(parsed);
    const CondorOptions& options = probe.base;
    const CaptureSide side = *probe.side;
    const bool call = side == CaptureSide::CALL;
    const std::uint64_t quantity = probe.lots * condor_lot_size;
    if (const auto refused = check_condor_guard(options)) {
        environment.err(refusal("guard", to_string(*refused)));
        return condor_exit_refused;
    }
    const LayeredConfigSource source{options.config, environment.configuration()};
    const std::uint64_t tick = *options.tick_paise;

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
                return condor_exit_refused;
            }
        }
    }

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
            environment.err(refusal("master_error", to_string(e->kind)));
            return condor_exit_setup_failed;
        }
    }

    auto health = read_with_retry(environment, *options.spot_file);
    if (const auto* e = std::get_if<MasterFileError>(&health)) {
        return file_failure(environment, "SPOT", *e);
    }
    const std::optional<std::uint64_t> spot =
        parse_spot_from_health_json(std::get<std::string>(health));
    if (!spot || *spot < 100000) {
        environment.err(refusal("spot_error", "SPOT_UNAVAILABLE"));
        return condor_exit_setup_failed;
    }
    const std::optional<std::string> date = environment.run_date();
    if (!date || !parse_master_date(*date) || date->size() != 10) {
        environment.err(refusal("setup_error", "RUN_DATE_UNAVAILABLE"));
        return condor_exit_setup_failed;
    }
    const OptionType type = call ? OptionType::CALL : OptionType::PUT;
    const std::optional<std::string> expiry = mapper.nearest_expiry(underlying, type, *date);
    if (!expiry) {
        environment.err(refusal("instrument_error", "EXPIRY_NOT_FOUND"));
        return condor_exit_setup_failed;
    }
    const std::uint64_t strike = probe_strike_paise(*spot, side, probe.otm_bp);
    const std::optional<MappedInstrument> m =
        mapper.resolve(OptionContractKey{underlying, *expiry, strike, type});
    if (!m || m->lot_size != condor_lot_size || (m->tick_size_paise != 0 && m->tick_size_paise != tick) ||
        m->xts_instrument_id > canary_max_instrument_id || m->dhan_security_id > canary_max_instrument_id) {
        std::string line = refusal("instrument_error", !m ? "NOT_FOUND" : "INVALID");
        append_field(line, "strike_paise", strike);
        environment.err(line);
        return condor_exit_setup_failed;
    }
    CondorPlan plan;
    plan.legs[0].role = call ? CondorLegRole::HEDGE_CE : CondorLegRole::HEDGE_PE;
    plan.legs[0].instrument = *m;

    auto ltp_text = read_with_retry(environment, *options.ltp_file);
    if (const auto* e = std::get_if<MasterFileError>(&ltp_text)) {
        return file_failure(environment, "LTP", *e);
    }
    const std::optional<LtpSnapshot> snapshot = parse_ltp_snapshot(std::get<std::string>(ltp_text));
    if (!snapshot) {
        environment.err(refusal("quote_error", "SNAPSHOT_UNREADABLE"));
        return condor_exit_setup_failed;
    }
    const std::uint64_t now_ns = environment.utc_now_ns();
    const std::uint64_t age_s =
        now_ns > snapshot->written_utc_ns ? (now_ns - snapshot->written_utc_ns) / 1000000000ULL : 0;
    const auto found = snapshot->ltp_paise.find(m->dhan_security_id);
    const std::optional<std::uint64_t> ltp =
        found == snapshot->ltp_paise.end() ? std::nullopt : std::optional<std::uint64_t>{found->second};
    const std::optional<std::string> statics = source.get(key_place_static_strings);
    const bool product_ok = statics && static_strings_carry_product(*statics, probe.product_type);

    std::string head = "probe plan";
    append_field(head, "side", call ? "CALL" : "PUT");
    append_field(head, "run", options.dry_run ? "DRY_RUN" : "LIVE");
    append_field(head, "expiry", *expiry);
    append_field(head, "spot_paise", *spot);
    append_field(head, "otm_bp", probe.otm_bp);
    append_field(head, "strike_paise", strike);
    append_field(head, "qty", quantity);
    append_field(head, "ltp_paise", ltp ? std::string_view{std::to_string(*ltp)} : std::string_view{"NONE"});
    if (ltp) {
        append_field(head, "buy_limit_paise", condor_round_up(*ltp + probe_entry_add_paise, tick));
    }
    append_field(head, "product", probe.product_type);
    append_field(head, "product_in_orders", product_ok ? "YES" : "NO");
    append_field(head, "snapshot_age_s", age_s);
    environment.out(head);
    const bool fresh = age_s <= options.stale_limit_s;
    if (options.dry_run) {
        std::string line = "probe dry_run=COMPLETE orders=NONE";
        append_field(line, "quoted", ltp ? "YES" : "NO");
        append_field(line, "snapshot_fresh", fresh ? "YES" : "NO");
        environment.out(line);
        return condor_exit_pass;
    }
    if (!product_ok) {
        environment.err(refusal("config_error", "PRODUCT_TYPE_NOT_IN_ORDERS"));
        return condor_exit_setup_failed;
    }
    if (!ltp || !fresh) {
        environment.err(refusal("quote_error", !fresh ? "SNAPSHOT_STALE" : "QUOTE_MISSING"));
        return condor_exit_setup_failed;
    }
    const std::string kill_file = source.get(key_kill_switch_file).value_or(std::string{});
    if (kill_switch_active(environment, kill_file)) {
        environment.err(refusal("risk_error", "KILL_SWITCH_ACTIVE"));
        return condor_exit_refused;
    }
    const std::optional<std::uint32_t> minute = environment.local_minute();
    if (!minute || *minute < condor_entry_open_minute || *minute >= options.exit_minute) {
        environment.err(refusal("window_error", "OUTSIDE_ENTRY_WINDOW"));
        return condor_exit_refused;
    }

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
        return config_failure(environment, ConfigError{ConfigErrorKind::MISSING,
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
    plan.exit_minute = options.exit_minute;
    plan.stale_limit_s = options.stale_limit_s;
    plan.ltp_file = *options.ltp_file;
    plan.state_file = *options.state_file;
    plan.kill_file = kill_file;
    plan.tag_seed = environment.order_tag_seed();
    if (!make_canary_tag(plan.orders.vocabulary.order.tag_prefix, plan.tag_seed)) {
        return config_failure(environment, ConfigError{ConfigErrorKind::INVALID_VALUE,
                                                       std::string{"LT_STRATEGY_TAG_PREFIX"}});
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
        environment.err(refusal("startup_error", to_string(e->kind)));
        return condor_exit_setup_failed;
    }
    const std::unique_ptr<HttpTransportPort> rest =
        std::get<std::unique_ptr<HttpTransportPort>>(std::move(made_rest));

    CondorOutcome outcome = CondorOutcome::MANUAL_ACTION_REQUIRED;
    std::int64_t realised = 0;
    try {
        LongProbeRun run{plan, quantity, *rest, credentials, environment};
        outcome = run.run();
        realised = run.realised();
    } catch (...) {
        environment.err("probe error=OUT_OF_MEMORY");
    }
    const int code = outcome == CondorOutcome::PASS   ? condor_exit_pass
                     : outcome == CondorOutcome::FAIL ? condor_exit_failed
                                                      : condor_exit_manual_action;
    std::string summary = "probe summary";
    append_field(summary, "outcome", to_string(outcome));
    append_signed(summary, "realised_paise", realised);
    environment.out(summary);
    if (code == condor_exit_manual_action) {
        environment.err("probe MANUAL_ACTION_REQUIRED: check the leg and any working order on the "
                        "dealer terminal now");
    }
    return code;
}

}  // namespace

int run_probe_cli(std::span<const std::string_view> args, CaptureEnvironment& environment) noexcept
{
    try {
        return run_cli(args, environment);
    } catch (...) {
        environment.err("probe refused: error=OUT_OF_MEMORY");
        return condor_exit_setup_failed;
    }
}

}  // namespace live_transport
