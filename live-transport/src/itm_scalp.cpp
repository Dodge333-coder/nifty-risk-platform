// V6 ITM spike scalp executor (include/live_transport/itm_scalp.hpp). The
// order machinery (login, place, book, cancel, LIVE-TR-017 uncertain
// resolution) follows the vol-capture strategy's (src/vol_capture.cpp), made
// event driven: one order at a time, advanced by poll(), never sleeping.
#include <live_transport/itm_scalp.hpp>

#include <algorithm>
#include <array>
#include <cstdio>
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
constexpr std::string_view operation_session = "itm_session";
constexpr std::string_view operation_place = "itm_place";
constexpr std::string_view operation_book = "itm_book";
constexpr std::string_view operation_cancel = "itm_cancel";
constexpr std::uint64_t ist_offset_s = 19800;  // +05:30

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

void append_rupees(std::string& out, std::string_view name, std::uint64_t paise)
{
    append_field(out, name, std::string_view{format_paise(paise)});
}

std::string signed_rupees(std::int64_t paise)
{
    const bool negative = paise < 0;
    std::string text = negative ? "-" : "";
    text.append(format_paise(static_cast<std::uint64_t>(negative ? -paise : paise)));
    return text;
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

// YYYY-MM-DDTHH:MM:SS+05:30 (days to civil date: H. Hinnant's algorithm).
std::string ist_text(std::uint64_t utc_ns)
{
    const auto secs = static_cast<std::int64_t>(utc_ns / 1000000000ULL + ist_offset_s);
    std::int64_t days = secs / 86400;
    const std::int64_t rem = secs % 86400;
    days += 719468;
    const std::int64_t era = days / 146097;
    const std::int64_t doe = days - era * 146097;
    const std::int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    std::int64_t year = yoe + era * 400;
    const std::int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const std::int64_t mp = (5 * doy + 2) / 153;
    const std::int64_t day = doy - (153 * mp + 2) / 5 + 1;
    const std::int64_t month = mp < 10 ? mp + 3 : mp - 9;
    if (month <= 2) {
        ++year;
    }
    char text[40] = {};
    std::snprintf(text, sizeof text, "%04lld-%02lld-%02lldT%02lld:%02lld:%02lld+05:30",
                  static_cast<long long>(year), static_cast<long long>(month),
                  static_cast<long long>(day), static_cast<long long>(rem / 3600),
                  static_cast<long long>(rem % 3600 / 60), static_cast<long long>(rem % 60));
    return std::string{text};
}

}  // namespace

// ---------------------------------------------------------------------------
// Pure functions
// ---------------------------------------------------------------------------

std::string_view to_string(ItmSide v) noexcept
{
    switch (v) {
    case ItmSide::CALL:
        return "CALL";
    case ItmSide::PUT:
        return "PUT";
    }
    return "INVALID";
}

std::string_view to_string(ItmExitReason v) noexcept
{
    switch (v) {
    case ItmExitReason::NONE:
        return "NONE";
    case ItmExitReason::STOP:
        return "STOP";
    case ItmExitReason::TRAIL:
        return "TRAIL";
    case ItmExitReason::TARGET:
        return "TARGET";
    case ItmExitReason::TIME:
        return "TIME";
    case ItmExitReason::EXIT_TIME:
        return "EXIT_TIME";
    case ItmExitReason::KILL:
        return "KILL";
    case ItmExitReason::RUN_KILL:
        return "RUN_KILL";
    case ItmExitReason::KEY:
        return "KEY";
    case ItmExitReason::STALE:
        return "STALE";
    }
    return "INVALID";
}

std::string_view to_string(ItmPhase v) noexcept
{
    switch (v) {
    case ItmPhase::FLAT:
        return "FLAT";
    case ItmPhase::ENTRY_SENT:
        return "ENTRY_SENT";
    case ItmPhase::HOLDING:
        return "HOLDING";
    case ItmPhase::EXITING:
        return "EXITING";
    case ItmPhase::MANUAL:
        return "MANUAL";
    }
    return "INVALID";
}

std::string_view to_string(ItmRefusal v) noexcept
{
    switch (v) {
    case ItmRefusal::NONE:
        return "NONE";
    case ItmRefusal::BUSY:
        return "BUSY";
    case ItmRefusal::MANUAL:
        return "MANUAL";
    case ItmRefusal::KILL:
        return "KILL";
    case ItmRefusal::RUN_KILL:
        return "RUN_KILL";
    case ItmRefusal::WINDOW:
        return "WINDOW";
    case ItmRefusal::LOTS:
        return "LOTS";
    case ItmRefusal::NO_QUOTE:
        return "NO_QUOTE";
    case ItmRefusal::STALE_QUOTE:
        return "STALE_QUOTE";
    case ItmRefusal::PREMIUM:
        return "PREMIUM";
    case ItmRefusal::NOT_LOGGED_IN:
        return "NOT_LOGGED_IN";
    case ItmRefusal::NOT_SENT:
        return "NOT_SENT";
    }
    return "INVALID";
}

ItmTrail itm_trail_start(std::uint64_t entry_paise, const ItmExitRule& rule) noexcept
{
    ItmTrail t;
    t.entry_paise = entry_paise;
    t.peak_paise = entry_paise;
    t.stop_paise = entry_paise > rule.stop_paise ? entry_paise - rule.stop_paise : 0;
    return t;
}

ItmExitReason itm_on_price(ItmTrail& t, const ItmExitRule& rule, std::uint64_t price_paise,
                           milliseconds held) noexcept
{
    if (price_paise != 0) {
        t.peak_paise = std::max(t.peak_paise, price_paise);
        if (!t.armed && rule.trail_paise != 0 && t.peak_paise >= t.entry_paise + rule.trail_arm_paise) {
            t.armed = true;
        }
        const std::uint64_t base = t.entry_paise > rule.stop_paise ? t.entry_paise - rule.stop_paise : 0;
        if (t.armed) {
            const std::uint64_t trailing = t.peak_paise > rule.trail_paise ? t.peak_paise - rule.trail_paise : 0;
            t.stop_paise = std::max(base, trailing);
        }
        if (rule.target_paise != 0 && price_paise >= t.entry_paise + rule.target_paise) {
            return ItmExitReason::TARGET;
        }
        if (price_paise <= t.stop_paise) {
            return t.armed && t.stop_paise > base ? ItmExitReason::TRAIL : ItmExitReason::STOP;
        }
    }
    if (held >= rule.max_hold) {
        return ItmExitReason::TIME;
    }
    return ItmExitReason::NONE;
}

std::uint64_t itm_entry_limit(std::uint64_t ltp_paise, std::uint64_t ask_paise,
                              std::uint64_t add_paise, std::uint64_t tick) noexcept
{
    const std::uint64_t reference = ask_paise != 0 ? ask_paise : ltp_paise;
    if (reference == 0) {
        return 0;
    }
    return std::min(condor_round_up(reference + add_paise, tick), condor_max_price_paise);
}

std::uint64_t itm_exit_limit(std::uint64_t reference_paise, std::uint32_t attempt,
                             std::uint64_t sub_paise, std::uint64_t tick) noexcept
{
    const std::uint64_t sub = attempt == 0   ? sub_paise
                              : attempt == 1 ? 2 * sub_paise
                                             : std::max(itm_exit_far_sub_paise, 2 * sub_paise);
    const std::uint64_t raw = reference_paise > sub + condor_floor_price_paise
                                  ? reference_paise - sub
                                  : condor_floor_price_paise;
    return condor_round_down(raw, tick);
}

// ---------------------------------------------------------------------------
// Instruments
// ---------------------------------------------------------------------------

const MappedInstrument* ItmInstrumentTable::find(std::uint64_t strike_paise, ItmSide side) const noexcept
{
    const OptionType type = side == ItmSide::CALL ? OptionType::CALL : OptionType::PUT;
    for (const MappedInstrument& m : instruments) {
        if (m.key.strike_paise == strike_paise && m.key.type == type) {
            return &m;
        }
    }
    return nullptr;
}

const MappedInstrument* ItmInstrumentTable::find_security(std::uint64_t dhan_security_id) const noexcept
{
    for (const MappedInstrument& m : instruments) {
        if (m.dhan_security_id == dhan_security_id) {
            return &m;
        }
    }
    return nullptr;
}

std::optional<ItmInstrumentTable>
build_itm_instrument_table(const InstrumentMapper& mapper, const std::string& underlying,
                           const std::string& expiry, std::uint64_t center_strike_paise,
                           std::uint32_t strikes_each_side, std::uint64_t tick) noexcept
{
    try {
        const std::uint64_t span = condor_strike_step_paise * strikes_each_side;
        if (center_strike_paise <= span || center_strike_paise % condor_strike_step_paise != 0) {
            return std::nullopt;
        }
        ItmInstrumentTable table;
        table.expiry = expiry;
        for (std::uint64_t strike = center_strike_paise - span; strike <= center_strike_paise + span;
             strike += condor_strike_step_paise) {
            for (const OptionType type : {OptionType::CALL, OptionType::PUT}) {
                const std::optional<MappedInstrument> m =
                    mapper.resolve(OptionContractKey{underlying, expiry, strike, type});
                if (!m || m->lot_size != condor_lot_size ||
                    (m->tick_size_paise != 0 && m->tick_size_paise != tick) ||
                    m->xts_instrument_id == 0 || m->xts_instrument_id > canary_max_instrument_id ||
                    m->dhan_security_id == 0 || m->dhan_security_id > canary_max_instrument_id) {
                    continue;
                }
                table.instruments.push_back(*m);
            }
        }
        if (table.instruments.empty()) {
            return std::nullopt;
        }
        return table;
    } catch (...) {
        return std::nullopt;
    }
}

// ---------------------------------------------------------------------------
// Plan
// ---------------------------------------------------------------------------

std::variant<ItmScalpPlan, ConfigError> load_itm_plan(const ConfigSource& source,
                                                      const ItmPlanInputs& in,
                                                      const ItmScalpParams& params) noexcept
{
    try {
        ItmScalpPlan out;
        out.params = params;
        CondorPlan& plan = out.base;
        auto loaded = load_rest_config(source);
        if (const auto* e = std::get_if<ConfigError>(&loaded)) {
            return *e;
        }
        out.rest = std::get<RestConfig>(std::move(loaded));
        auto session_vocabulary = load_drill_rest_vocabulary(source);
        if (const auto* e = std::get_if<ConfigError>(&session_vocabulary)) {
            return *e;
        }
        auto vocabulary = load_strategy_vocabulary(source);
        if (const auto* e = std::get_if<ConfigError>(&vocabulary)) {
            return *e;
        }
        const std::optional<std::string> statics = source.get(key_place_static_strings);
        if (!statics || !static_strings_carry_product(*statics, capture_product_nrml)) {
            return ConfigError{ConfigErrorKind::INVALID_VALUE, std::string{key_place_static_strings}};
        }
        const std::optional<std::string> price_field = source.get(key_condor_book_price_field);
        if (!price_field || !is_protocol_identifier(*price_field)) {
            return ConfigError{price_field ? ConfigErrorKind::INVALID_VALUE : ConfigErrorKind::MISSING,
                               std::string{key_condor_book_price_field}};
        }
        const std::pair<std::string*, std::pair<const std::string*, std::string_view>> targets[] = {
            {&plan.orders.session_target, {&in.session_path, flag_session_path}},
            {&plan.orders.orders_target, {&in.orders_path, flag_orders_path}},
            {&plan.orders.place_target, {&in.place_path, flag_place_path}},
            {&plan.orders.cancel_target, {&in.cancel_path, flag_cancel_path}},
        };
        for (const auto& [target_out, target_in] : targets) {
            std::optional<std::string> target = compose_target(out.rest, in.rest_base_uri, *target_in.first);
            if (!target) {
                return ConfigError{ConfigErrorKind::INVALID_VALUE, std::string{target_in.second}};
            }
            *target_out = std::move(*target);
        }
        plan.orders.session_vocabulary = std::get<DrillRestVocabulary>(std::move(session_vocabulary));
        plan.orders.vocabulary = std::get<StrategyVocabulary>(std::move(vocabulary));
        plan.orders.instrument.lot_size = condor_lot_size;
        plan.orders.instrument.tick_paise = in.tick_paise;
        plan.price_field = *price_field;
        plan.tick_paise = in.tick_paise;
        plan.exit_minute = in.exit_minute;
        plan.stale_limit_s = in.stale_limit_s;
        plan.state_file = in.state_file;
        plan.tag_seed = in.tag_seed;
        plan.kill_file = source.get(key_kill_switch_file).value_or(std::string{});
        plan.run_kill_file = source.get(key_run_kill_file).value_or(std::string{});
        for (const auto& [file, key] : {std::pair{&plan.kill_file, key_kill_switch_file},
                                        std::pair{&plan.run_kill_file, key_run_kill_file}}) {
            if (!file->empty() && !is_valid_condor_file_path(*file)) {
                return ConfigError{ConfigErrorKind::INVALID_VALUE, std::string{key}};
            }
        }
        const std::optional<milliseconds> resolve = load_uncertain_resolve(source);
        if (!resolve) {
            return ConfigError{ConfigErrorKind::INVALID_VALUE, std::string{key_uncertain_resolve_ms}};
        }
        plan.uncertain_resolve = *resolve;
        if (!make_canary_tag(plan.orders.vocabulary.order.tag_prefix, plan.tag_seed)) {
            return ConfigError{ConfigErrorKind::INVALID_VALUE, std::string{"LT_STRATEGY_TAG_PREFIX"}};
        }
        return out;
    } catch (...) {
        return ConfigError{ConfigErrorKind::OUT_OF_MEMORY, {}};
    }
}

// ---------------------------------------------------------------------------
// Executor
// ---------------------------------------------------------------------------

ItmScalpExecutor::ItmScalpExecutor(const ItmScalpPlan& plan, HttpTransportPort& rest,
                                   CondorEnvironment& environment)
    : plan_{plan}, rest_{rest}, env_{environment}, order_plan_{plan.base.orders}
{
}

void ItmScalpExecutor::log(std::string line)
{
    env_.out(line);
}

void ItmScalpExecutor::persist(ItmPhase phase)
{
    try {
        const std::uint64_t now = env_.utc_now_ns();
        const MappedInstrument& m = position_.instrument;
        std::string s = "{\"schema\":\"itm_scalp_state/1\",\"phase\":\"";
        s.append(to_string(phase));
        s.append("\",\"side\":\"");
        s.append(to_string(position_.side));
        s.append("\",\"strike\":");
        s.append(std::to_string(m.key.strike_paise / 100));
        s.append(",\"expiry\":\"");
        s.append(m.key.expiry_date);
        s.append("\",\"security_id\":");
        s.append(std::to_string(m.dhan_security_id));
        s.append(",\"xts_instrument_id\":");
        s.append(std::to_string(m.xts_instrument_id));
        s.append(",\"qty\":");
        s.append(std::to_string(phase == ItmPhase::ENTRY_SENT ? ordered_qty_ : open_qty_));
        s.append(",\"entry_price\":\"");
        s.append(format_paise(trail_.entry_paise));
        s.append("\",\"peak\":\"");
        s.append(format_paise(trail_.peak_paise));
        s.append("\",\"stop\":\"");
        s.append(format_paise(trail_.stop_paise));
        s.append("\",\"tag\":\"");
        s.append(order_plan_.vocabulary.order.tag_prefix);
        s.append("\",\"trades\":");
        s.append(std::to_string(totals_.trades));
        s.append(",\"realised_paise\":");
        s.append(std::to_string(totals_.realised_paise));
        s.append(",\"updated_utc_ns\":");
        s.append(std::to_string(now));
        s.append(",\"updated_ist\":\"");
        s.append(ist_text(now));
        s.append("\"}\n");
        if (!env_.write_file_atomic(plan_.base.state_file, s)) {
            env_.err("itm state_error=WRITE_FAILED");
        }
    } catch (...) {
        env_.err("itm state_error=OUT_OF_MEMORY");
    }
}

HttpResult ItmScalpExecutor::send(HttpRequest& request)
{
    try {
        HttpHeader& header = request.headers.emplace_back();
        header.name = order_plan_.session_vocabulary.auth_header;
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

bool ItmScalpExecutor::login(const DrillRestCredentials& credentials) noexcept
{
    try {
        HttpRequest request{
            std::string{operation_session}, HttpMethod::POST, order_plan_.session_target, {}, {}};
        std::optional<SecretString> body =
            HandshakeDrill::compose_session_body(order_plan_.session_vocabulary, credentials);
        if (!body) {
            log("itm step=SESSION result=FAIL error=REQUEST_COMPOSITION_FAILED");
            return false;
        }
        request.headers.push_back(HttpHeader{"Content-Type", "application/json"});
        request.body.reserve(body->view().size());
        request.body.append(body->view());
        HttpResult result = rest_.send(request);
        secure_wipe(request.body);
        std::string line = "itm step=SESSION";
        if (!result.has_response()) {
            append_field(line, "result", "FAIL");
            append_field(line, "error", to_string(result.failure()));
        } else {
            append_field(line, "http_status", static_cast<std::uint64_t>(result.response().status));
            if (result.response().status != http_ok) {
                append_field(line, "result", "FAIL");
            } else {
                auto taken = json_take_credential(result.response().body,
                                                  order_plan_.session_vocabulary.token_path);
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
        if (token_) {
            persist(ItmPhase::FLAT);
        }
        return token_.has_value();
    } catch (...) {
        env_.err("itm step=SESSION result=FAIL error=OUT_OF_MEMORY");
        return false;
    }
}

const ItmScalpExecutor::Quote* ItmScalpExecutor::quote(std::uint64_t security_id) const noexcept
{
    for (const Quote& q : quotes_) {
        if (q.security_id == security_id && security_id != 0) {
            return &q;
        }
    }
    return nullptr;
}

// Sends the order at once; the log line is written after the send.
void ItmScalpExecutor::place(Working& w, std::uint64_t xts_instrument_id)
{
    const CanaryVocabulary& v = order_plan_.vocabulary.order;
    std::optional<std::string> tag =
        make_canary_tag(v.tag_prefix, plan_.base.tag_seed + tag_counter_++);
    std::optional<std::string> body;
    if (tag) {
        w.tag = std::move(*tag);
        order_plan_.instrument.xts_instrument_id = xts_instrument_id;
        body = StrategyDrill::compose_place_body(
            order_plan_, w.buy ? std::string_view{v.side_buy_value}
                               : std::string_view{order_plan_.vocabulary.side_sell_value},
            w.quantity, w.limit_paise, w.tag);
    }
    std::optional<std::uint16_t> status;
    if (!body) {
        w.placed = Placed::NOT_SENT;
    } else {
        HttpRequest request{std::string{operation_place},
                            HttpMethod::POST,
                            order_plan_.place_target,
                            {HttpHeader{"Content-Type", "application/json"}},
                            std::move(*body)};
        HttpResult result = send(request);
        if (!result.has_response()) {
            w.placed = result.failure() == TransportFailure::NOT_SENT ? Placed::NOT_SENT
                                                                        : Placed::UNCERTAIN;
        } else {
            status = result.response().status;
            if (*status == http_ok) {
                auto id = read_canary_order_id(result.response().body, v);
                if (std::holds_alternative<JsonPathError>(id)) {
                    w.placed = Placed::UNCERTAIN;
                } else {
                    w.order_id = std::get<CanaryOrderId>(std::move(id));
                    w.placed = Placed::OK;
                }
            } else {
                w.placed = *status >= 400 && *status < 500 ? Placed::REFUSED : Placed::UNCERTAIN;
            }
        }
        wipe_response(result);
    }
    std::string line = "itm event=PLACE";
    append_field(line, "side", w.buy ? "BUY" : "SELL");
    append_field(line, "option", to_string(position_.side));
    append_field(line, "strike", position_.instrument.key.strike_paise / 100);
    append_field(line, "qty", w.quantity);
    append_rupees(line, "limit", w.limit_paise);
    if (status) {
        append_field(line, "http_status", static_cast<std::uint64_t>(*status));
    }
    append_field(line, "result",
                 w.placed == Placed::OK        ? "OK"
                 : w.placed == Placed::REFUSED ? "REFUSED"
                 : w.placed == Placed::NOT_SENT ? "NOT_SENT"
                                                : "UNCERTAIN");
    log(std::move(line));
}

bool ItmScalpExecutor::read_book()
{
    Working& w = working_;
    HttpRequest request{
        std::string{operation_book}, HttpMethod::GET, order_plan_.orders_target, {}, {}};
    HttpResult result = send(request);
    bool ok = result.has_response() && result.response().status == http_ok;
    if (!ok) {
        // LIVE-TR-017: a failed read changes nothing; the last good read stands.
        std::string line = "itm event=BOOK_READ result=FAIL";
        if (result.has_response()) {
            append_field(line, "http_status", static_cast<std::uint64_t>(result.response().status));
        } else {
            append_field(line, "error", to_string(result.failure()));
        }
        log(std::move(line));
    } else {
        const std::string_view body = result.response().body;
        const auto& path = order_plan_.session_vocabulary.orders_array_path;
        const CanaryVocabulary& v = order_plan_.vocabulary.order;
        auto read = read_canary_book(body, path, v, w.tag);
        if (std::holds_alternative<JsonPathError>(read)) {
            ok = false;
        } else {
            ++w.good_reads;
            CanaryBookEntry entry = std::get<CanaryBookEntry>(std::move(read));
            if (entry.order_id) {
                if (!w.order_id) {
                    w.order_id = entry.order_id;
                } else if (w.order_id->text != entry.order_id->text) {
                    entry.state = CanaryOrderState::AMBIGUOUS;
                }
            }
            w.entry = std::move(entry);
            const std::string fields[] = {v.book_tag_field, plan_.base.price_field};
            auto rows = read_json_object_rows(body, path, fields);
            if (const auto* table = std::get_if<0>(&rows)) {
                for (const auto& row : *table) {
                    if (row[0] && *row[0] == w.tag && row[1]) {
                        w.average_paise = parse_rupees_paise(*row[1]);
                    }
                }
            }
        }
    }
    wipe_response(result);
    w.last_read_ok = ok;
    return ok;
}

void ItmScalpExecutor::cancel(Working& w)
{
    if (!w.order_id) {
        return;
    }
    auto composed = StrategyDrill::compose_cancel(order_plan_, *w.order_id, w.tag);
    if (!composed) {
        return;
    }
    const HttpMethod method = order_plan_.vocabulary.order.cancel_method;
    HttpRequest request{std::string{operation_cancel}, method, std::move(composed->first), {},
                        std::move(composed->second)};
    if (!request.body.empty()) {
        request.headers.push_back(HttpHeader{"Content-Type", "application/json"});
    }
    HttpResult result = send(request);
    std::string line = "itm event=CANCEL";
    append_field(line, "side", w.buy ? "BUY" : "SELL");
    if (result.has_response()) {
        append_field(line, "http_status", static_cast<std::uint64_t>(result.response().status));
    } else {
        append_field(line, "error", to_string(result.failure()));
    }
    wipe_response(result);
    log(std::move(line));
}

// One step of the working order: read the book, settle, or act on its deadline
// (fill window -> resolve an unknown placement or cancel; cancel window ->
// uncertain). A failed read at a deadline is read again first (bounded).
void ItmScalpExecutor::advance_order(TimePoint now)
{
    Working& w = working_;
    next_book_at_ = now + plan_.params.book_poll;
    if (w.placed != Placed::NOT_SENT && w.placed != Placed::NOT_PLACED) {
        read_book();
    }
    if (w.placed == Placed::UNCERTAIN && w.entry && w.entry->state != CanaryOrderState::ABSENT) {
        w.placed = Placed::OK;
        log(std::string{"itm event=UNCERTAIN_RESOLVED result=FOUND side="} + (w.buy ? "BUY" : "SELL"));
        if (w.stage == Stage::RESOLVING) {
            w.stage = Stage::WAIT_FILL;
            w.deadline = now;  // The fill window is over: cancel what is still working.
        }
    }
    const auto settled = [&] {
        if (w.placed == Placed::NOT_SENT || w.placed == Placed::NOT_PLACED) {
            return true;
        }
        if (!w.entry) {
            return false;
        }
        const CanaryOrderState s = w.entry->state;
        if (s == CanaryOrderState::AMBIGUOUS || w.entry->filled >= w.quantity || is_final(s)) {
            return true;
        }
        return w.placed == Placed::REFUSED && s == CanaryOrderState::ABSENT;
    };
    const auto finish = [&](bool resolved) {
        bool certain = resolved;
        if (resolved) {
            if (w.placed == Placed::NOT_SENT || w.placed == Placed::NOT_PLACED) {
                certain = true;
            } else if (!w.entry) {
                certain = false;
            } else {
                const CanaryBookEntry& e = *w.entry;
                if (e.state == CanaryOrderState::AMBIGUOUS || e.filled > w.quantity) {
                    certain = false;
                } else if (e.filled == w.quantity || is_final(e.state)) {
                    certain = true;
                } else {
                    certain = e.state == CanaryOrderState::ABSENT && w.placed == Placed::REFUSED;
                }
            }
        }
        std::string line = "itm event=ORDER";
        append_field(line, "side", w.buy ? "BUY" : "SELL");
        append_field(line, "state",
                     w.placed == Placed::NOT_PLACED ? std::string_view{"NOT_PLACED"}
                     : w.placed == Placed::NOT_SENT ? std::string_view{"NOT_SENT"}
                     : w.entry                      ? to_string(w.entry->state)
                                                    : std::string_view{"UNREAD"});
        append_field(line, "filled", w.entry && w.placed != Placed::NOT_PLACED ? w.entry->filled : 0);
        if (w.average_paise) {
            append_rupees(line, "avg", *w.average_paise);
        }
        append_field(line, "certain", certain ? "YES" : "NO");
        log(std::move(line));
        w.active = false;
        if (w.buy) {
            finish_entry(certain, now);
        } else {
            finish_exit(certain, now);
        }
    };
    if (settled()) {
        finish(true);
        return;
    }
    if (now < w.deadline) {
        return;
    }
    if (!w.last_read_ok && w.deadline_retries < condor_book_deadline_retries) {
        ++w.deadline_retries;
        next_book_at_ = now;
        return;
    }
    w.deadline_retries = 0;
    switch (w.stage) {
    case Stage::WAIT_FILL: {
        if (w.placed == Placed::UNCERTAIN) {
            w.stage = Stage::RESOLVING;
            w.reads_at_resolve = w.good_reads;
            w.deadline = now + plan_.base.uncertain_resolve;
            std::string line = "itm event=UNCERTAIN_RESOLVE";
            append_field(line, "side", w.buy ? "BUY" : "SELL");
            append_field(line, "window_ms", static_cast<std::uint64_t>(plan_.base.uncertain_resolve.count()));
            log(std::move(line));
            return;
        }
        cancel(w);
        w.stage = Stage::CANCELLING;
        w.deadline = now + order_plan_.vocabulary.order.state_timeout;
        next_book_at_ = now;
        return;
    }
    case Stage::RESOLVING:
        if (w.good_reads - w.reads_at_resolve >= condor_uncertain_min_good_reads) {
            w.placed = Placed::NOT_PLACED;
            log(std::string{"itm event=UNCERTAIN_RESOLVED result=ABSENT side="} + (w.buy ? "BUY" : "SELL"));
            finish(true);
        } else {
            log(std::string{"itm event=UNCERTAIN_RESOLVED result=UNREADABLE side="} + (w.buy ? "BUY" : "SELL"));
            finish(false);
        }
        return;
    case Stage::CANCELLING:
        finish(false);  // The cancel was not confirmed in time.
        return;
    }
}

void ItmScalpExecutor::go_manual(std::string_view why)
{
    phase_ = ItmPhase::MANUAL;
    totals_.realised_paise += trade_realised_;
    trade_realised_ = 0;
    std::string line = "itm MANUAL";
    append_field(line, "reason", why);
    append_field(line, "open_qty", open_qty_);
    log(std::move(line));
    persist(ItmPhase::MANUAL);
    env_.err("itm MANUAL_ACTION_REQUIRED: check the position and any working order on the dealer "
             "terminal now; no further V6 entries today");
}

void ItmScalpExecutor::finish_entry(bool certain, TimePoint now)
{
    if (!certain) {
        open_qty_ = ordered_qty_;  // An uncertain order counts as fully open.
        go_manual("ENTRY_UNCERTAIN");
        return;
    }
    const std::uint64_t filled =
        working_.entry && working_.placed != Placed::NOT_PLACED && working_.placed != Placed::NOT_SENT
            ? std::min(working_.entry->filled, ordered_qty_)
            : 0;
    if (filled == 0) {
        ++totals_.not_filled;
        phase_ = ItmPhase::FLAT;
        pending_exit_ = ItmExitReason::NONE;
        log("itm step=BUY result=FAIL error=NOT_FILLED");
        persist(ItmPhase::FLAT);
        return;
    }
    open_qty_ = filled;
    bought_qty_ = filled;
    trade_realised_ = 0;
    trail_ = itm_trail_start(working_.average_paise.value_or(working_.limit_paise), rule_);
    held_since_ = now;
    last_hold_log_ = now;
    phase_ = ItmPhase::HOLDING;
    std::string line = "itm step=BUY result=PASS";
    append_field(line, "option", to_string(position_.side));
    append_field(line, "strike", position_.instrument.key.strike_paise / 100);
    append_field(line, "qty", filled);
    append_rupees(line, "price", trail_.entry_paise);
    append_rupees(line, "stop", trail_.stop_paise);
    if (filled != ordered_qty_) {
        append_field(line, "partial", "YES");
    }
    log(std::move(line));
    persist(ItmPhase::HOLDING);
    if (pending_exit_ != ItmExitReason::NONE) {
        start_exit(pending_exit_, now);
    }
}

void ItmScalpExecutor::start_exit(ItmExitReason reason, TimePoint now)
{
    if (phase_ != ItmPhase::HOLDING) {
        return;
    }
    exit_reason_ = reason;
    exit_attempt_ = 0;
    send_sell(now);
    std::string line = "itm exit";
    append_field(line, "reason", to_string(reason));
    const Quote* q = quote(position_.instrument.dhan_security_id);
    append_rupees(line, "price", q ? (q->bid != 0 ? q->bid : q->ltp) : 0);
    append_field(line, "qty", open_qty_);
    append_rupees(line, "peak", trail_.peak_paise);
    append_rupees(line, "stop", trail_.stop_paise);
    log(std::move(line));
}

// The SELL leaves before anything is logged or written.
void ItmScalpExecutor::send_sell(TimePoint now)
{
    const Quote* q = quote(position_.instrument.dhan_security_id);
    std::uint64_t reference = q ? (q->bid != 0 ? q->bid : q->ltp) : 0;
    if (reference == 0) {
        reference = trail_.entry_paise;
    }
    Working& w = working_;
    w = Working{};
    w.active = true;
    w.buy = false;
    w.quantity = open_qty_;
    w.limit_paise = itm_exit_limit(reference, exit_attempt_, plan_.params.exit_sub_paise, plan_.base.tick_paise);
    w.deadline = now + plan_.params.exit_window;
    phase_ = ItmPhase::EXITING;
    place(w, position_.instrument.xts_instrument_id);
    next_book_at_ = w.placed == Placed::NOT_SENT ? now : now + plan_.params.book_poll;
    persist(ItmPhase::EXITING);
}

void ItmScalpExecutor::finish_exit(bool certain, TimePoint now)
{
    if (!certain) {
        go_manual("EXIT_UNCERTAIN");
        return;
    }
    const std::uint64_t filled =
        working_.entry && working_.placed != Placed::NOT_PLACED && working_.placed != Placed::NOT_SENT
            ? std::min(working_.entry->filled, open_qty_)
            : 0;
    // A SELL fills at or above its limit: the limit is a safe basis.
    trade_realised_ += signed_value(working_.average_paise.value_or(working_.limit_paise),
                                    trail_.entry_paise, filled);
    open_qty_ -= filled;
    if (open_qty_ == 0) {
        ++totals_.trades;
        totals_.realised_paise += trade_realised_;
        totals_.last_exit = exit_reason_;
        phase_ = ItmPhase::FLAT;
        std::string line = "itm done";
        append_field(line, "reason", to_string(exit_reason_));
        append_field(line, "qty", bought_qty_);
        append_field(line, "pnl_points",
                     signed_rupees(trade_realised_ / static_cast<std::int64_t>(std::max<std::uint64_t>(bought_qty_, 1))));
        append_signed(line, "realised_paise", trade_realised_);
        log(std::move(line));
        trade_realised_ = 0;
        persist(ItmPhase::FLAT);
        return;
    }
    ++exit_attempt_;
    if (exit_attempt_ >= plan_.params.exit_tries) {
        log("itm exit result=MANUAL error=NOT_FILLED_AFTER_TRIES");
        go_manual("EXIT_NOT_FILLED");
        return;
    }
    std::string line = "itm event=EXIT_REPRICE";
    append_field(line, "attempt", static_cast<std::uint64_t>(exit_attempt_));
    append_field(line, "open_qty", open_qty_);
    phase_ = ItmPhase::HOLDING;  // send_sell() moves it to EXITING again.
    send_sell(now);
    log(std::move(line));
}

ItmRefusal ItmScalpExecutor::enter(const ItmEntry& entry, TimePoint now) noexcept
{
    try {
        const auto refuse = [&](ItmRefusal r) {
            std::string line = "itm entry refused";
            append_field(line, "reason", to_string(r));
            append_field(line, "option", to_string(entry.side));
            append_field(line, "strike", entry.instrument.key.strike_paise / 100);
            log(std::move(line));
            return r;
        };
        if (phase_ == ItmPhase::MANUAL) {
            return refuse(ItmRefusal::MANUAL);
        }
        if (phase_ != ItmPhase::FLAT) {
            return refuse(ItmRefusal::BUSY);
        }
        if (!token_) {
            return refuse(ItmRefusal::NOT_LOGGED_IN);
        }
        if (entry.lots == 0 || entry.lots > plan_.params.max_lots) {
            return refuse(ItmRefusal::LOTS);
        }
        const std::optional<std::uint32_t> minute = env_.local_minute();
        if (!minute || *minute < condor_entry_open_minute || *minute >= plan_.base.exit_minute) {
            return refuse(ItmRefusal::WINDOW);
        }
        if (run_killed_ || kill_switch_active(env_, plan_.base.run_kill_file)) {
            run_killed_ = true;
            return refuse(ItmRefusal::RUN_KILL);
        }
        if (kill_switch_active(env_, plan_.base.kill_file)) {
            return refuse(ItmRefusal::KILL);
        }
        const Quote* q = quote(entry.instrument.dhan_security_id);
        if (q == nullptr) {
            return refuse(ItmRefusal::NO_QUOTE);
        }
        if (now - q->at > std::chrono::seconds{plan_.base.stale_limit_s}) {
            return refuse(ItmRefusal::STALE_QUOTE);
        }
        const std::uint64_t premium = q->ask != 0 ? q->ask : q->ltp;
        if (premium == 0) {
            return refuse(ItmRefusal::NO_QUOTE);
        }
        if (premium > entry.max_premium_paise) {
            return refuse(ItmRefusal::PREMIUM);
        }
        position_ = entry;
        rule_ = entry.rule.value_or(plan_.params.rule);
        ordered_qty_ = entry.lots * condor_lot_size;
        open_qty_ = 0;
        bought_qty_ = 0;
        pending_exit_ = ItmExitReason::NONE;
        exit_reason_ = ItmExitReason::NONE;
        trail_ = ItmTrail{};
        Working& w = working_;
        w = Working{};
        w.active = true;
        w.buy = true;
        w.quantity = ordered_qty_;
        w.limit_paise = itm_entry_limit(q->ltp, q->ask, plan_.params.entry_add_paise, plan_.base.tick_paise);
        w.deadline = now + plan_.params.entry_fill;
        phase_ = ItmPhase::ENTRY_SENT;
        persist(ItmPhase::ENTRY_SENT);  // Before the order: a crash leaves a non-FLAT state.
        // Each trade starts a new hundred: tag = prefix + seed + 100 * trade + order, so the
        // Strategy P&L page (run = tag without its last 2 digits) shows one row per trade.
        tag_counter_ = (tag_counter_ / 100 + 1) * 100;
        place(w, entry.instrument.xts_instrument_id);
        if (w.placed == Placed::NOT_SENT) {
            w.active = false;
            phase_ = ItmPhase::FLAT;
            persist(ItmPhase::FLAT);
            return ItmRefusal::NOT_SENT;
        }
        next_book_at_ = now + plan_.params.book_poll;
        return ItmRefusal::NONE;
    } catch (...) {
        env_.err("itm error=OUT_OF_MEMORY step=ENTRY");
        if (phase_ == ItmPhase::ENTRY_SENT) {
            open_qty_ = ordered_qty_;
            phase_ = ItmPhase::MANUAL;
        }
        return ItmRefusal::NOT_SENT;
    }
}

void ItmScalpExecutor::on_tick(std::uint64_t security_id, std::uint64_t ltp_paise,
                               std::uint64_t bid_paise, std::uint64_t ask_paise, TimePoint now) noexcept
{
    try {
        Quote* slot = nullptr;
        for (Quote& q : quotes_) {
            if (q.security_id == security_id) {
                slot = &q;
                break;
            }
        }
        if (slot == nullptr) {
            slot = &quotes_[next_slot_];
            next_slot_ = (next_slot_ + 1) % quotes_.size();
        }
        *slot = Quote{security_id, ltp_paise, bid_paise, ask_paise, now};
        if (phase_ != ItmPhase::HOLDING || security_id != position_.instrument.dhan_security_id) {
            return;
        }
        const std::uint64_t price = bid_paise != 0 ? bid_paise : ltp_paise;
        const ItmExitReason reason = itm_on_price(
            trail_, rule_, price, std::chrono::duration_cast<milliseconds>(now - held_since_));
        if (reason != ItmExitReason::NONE) {
            start_exit(reason, now);
            return;
        }
        if (now - last_hold_log_ >= itm_hold_log_every) {
            last_hold_log_ = now;
            std::string line = "itm hold";
            append_rupees(line, "price", price);
            append_rupees(line, "peak", trail_.peak_paise);
            append_rupees(line, "stop", trail_.stop_paise);
            append_field(line, "trail", trail_.armed ? "ARMED" : "OFF");
            log(std::move(line));
        }
    } catch (...) {
        env_.err("itm error=OUT_OF_MEMORY step=TICK");
    }
}

void ItmScalpExecutor::request_exit(ItmExitReason reason, TimePoint now) noexcept
{
    try {
        if (phase_ == ItmPhase::HOLDING) {
            start_exit(reason, now);
        } else if (phase_ == ItmPhase::ENTRY_SENT && pending_exit_ == ItmExitReason::NONE) {
            pending_exit_ = reason;
        }
    } catch (...) {
        env_.err("itm error=OUT_OF_MEMORY step=EXIT");
    }
}

void ItmScalpExecutor::poll(TimePoint now) noexcept
{
    try {
        if (working_.active && now >= next_book_at_) {
            advance_order(now);
        }
        if (phase_ == ItmPhase::MANUAL) {
            return;
        }
        std::optional<ItmExitReason> reason;
        if (now >= next_kill_check_) {
            next_kill_check_ = now + itm_kill_check_every;
            if (kill_switch_active(env_, plan_.base.kill_file)) {
                reason = ItmExitReason::KILL;
            } else if (run_killed_ || kill_switch_active(env_, plan_.base.run_kill_file)) {
                run_killed_ = true;
                reason = ItmExitReason::RUN_KILL;
            }
        }
        if (!reason && phase_ != ItmPhase::FLAT && env_.operator_exit_requested()) {
            reason = ItmExitReason::KEY;
        }
        if (!reason && (phase_ == ItmPhase::HOLDING || phase_ == ItmPhase::ENTRY_SENT)) {
            const std::optional<std::uint32_t> minute = env_.local_minute();
            if (!minute || *minute >= plan_.base.exit_minute) {
                reason = ItmExitReason::EXIT_TIME;
            }
        }
        if (!reason && phase_ == ItmPhase::HOLDING) {
            const Quote* q = quote(position_.instrument.dhan_security_id);
            if (now - held_since_ >= rule_.max_hold) {
                reason = ItmExitReason::TIME;
            } else if (q == nullptr || now - q->at > std::chrono::seconds{plan_.base.stale_limit_s}) {
                reason = ItmExitReason::STALE;
            }
        }
        if (reason) {
            request_exit(*reason, now);
        }
    } catch (...) {
        env_.err("itm error=OUT_OF_MEMORY step=POLL");
    }
}

ItmStatus ItmScalpExecutor::status() const noexcept
{
    ItmStatus s = totals_;
    s.phase = phase_;
    s.side = position_.side;
    s.strike_paise = position_.instrument.key.strike_paise;
    s.open_qty = phase_ == ItmPhase::ENTRY_SENT ? 0 : open_qty_;
    s.entry_paise = trail_.entry_paise;
    s.peak_paise = trail_.peak_paise;
    s.stop_paise = trail_.stop_paise;
    return s;
}

int ItmScalpExecutor::exit_code() const noexcept
{
    return phase_ == ItmPhase::MANUAL ? condor_exit_manual_action : condor_exit_pass;
}

// ---------------------------------------------------------------------------
// Command line (standalone tool)
// ---------------------------------------------------------------------------

std::variant<ItmOptions, DrillArgFailure>
parse_itm_arguments(std::span<const std::string_view> args) noexcept
{
    try {
        ItmOptions o;
        bool execute = false;
        bool premium_given = false;
        bool exit_time_given = false;
        bool stale_given = false;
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
            constexpr std::string_view own[] = {
                flag_execute_itm,      flag_side,          flag_itm_strike,   flag_lots,
                flag_product_type,     flag_entry_limit_add, flag_entry_fill_s, flag_entry_max_premium,
                flag_stop_pts,         flag_trail_arm_pts, flag_trail_pts,    flag_target_pts,
                flag_max_hold_s,       flag_exit_limit_sub, flag_exit_tries,  flag_book_poll_ms};
            const auto known = std::find(std::begin(own), std::end(own), name);
            if (known == std::end(own)) {
                exit_time_given = exit_time_given || name == flag_exit_time;
                stale_given = stale_given || name == flag_stale_limit_s;
                forwarded.push_back(arg);
                origin.push_back(i);
                continue;
            }
            const std::string_view flag = *known;
            if (std::find(seen.begin(), seen.end(), flag) != seen.end()) {
                return fail(DrillArgError::DUPLICATE, flag);
            }
            seen.push_back(flag);
            if (flag == flag_execute_itm) {
                if (eq != std::string_view::npos) {
                    return fail(DrillArgError::MALFORMED, flag);
                }
                execute = true;
                continue;
            }
            if (eq == std::string_view::npos) {
                return fail(DrillArgError::MALFORMED, flag);
            }
            const auto rupees_in = [&](std::uint64_t lo, std::uint64_t hi) -> std::optional<std::uint64_t> {
                const auto p = parse_rupees_paise(value);
                if (!p || *p < lo || *p > hi) {
                    return std::nullopt;
                }
                return p;
            };
            const auto count_in = [&](std::uint64_t lo, std::uint64_t hi) -> std::optional<std::uint64_t> {
                const auto n = parse_small(value, 6);
                if (!n || *n < lo || *n > hi) {
                    return std::nullopt;
                }
                return n;
            };
            std::optional<std::uint64_t> got;
            if (flag == flag_side) {
                if (value == "CALL") {
                    o.side = ItmSide::CALL;
                } else if (value == "PUT") {
                    o.side = ItmSide::PUT;
                } else {
                    return fail(DrillArgError::INVALID_VALUE, flag);
                }
                continue;
            }
            if (flag == flag_product_type) {  // NRML only.
                if (value != capture_product_nrml) {
                    return fail(DrillArgError::INVALID_VALUE, flag);
                }
                o.product_type = std::string{value};
                continue;
            }
            if (flag == flag_itm_strike) {
                got = count_in(1000, 100000);
                if (got && *got % 50 != 0) {
                    got.reset();
                }
                if (got) {
                    o.strike_paise = *got * 100;
                }
            } else if (flag == flag_lots) {
                got = count_in(1, itm_max_lots);
                if (got) {
                    o.lots = *got;
                }
            } else if (flag == flag_entry_limit_add) {
                got = rupees_in(0, itm_max_entry_add_paise);
                if (got) {
                    o.params.entry_add_paise = *got;
                }
            } else if (flag == flag_entry_fill_s) {
                got = count_in(1, 30);
                if (got) {
                    o.params.entry_fill = milliseconds{static_cast<long long>(*got) * 1000};
                }
            } else if (flag == flag_entry_max_premium) {
                got = rupees_in(itm_min_premium_paise, itm_max_premium_paise);
                if (got) {
                    o.max_premium_paise = *got;
                    premium_given = true;
                }
            } else if (flag == flag_stop_pts) {
                got = rupees_in(100, 10000);
                if (got) {
                    o.params.rule.stop_paise = *got;
                }
            } else if (flag == flag_trail_arm_pts) {
                got = rupees_in(0, 10000);
                if (got) {
                    o.params.rule.trail_arm_paise = *got;
                }
            } else if (flag == flag_trail_pts) {
                got = rupees_in(0, 10000);
                if (got) {
                    o.params.rule.trail_paise = *got;
                }
            } else if (flag == flag_target_pts) {
                got = rupees_in(0, 50000);
                if (got) {
                    o.params.rule.target_paise = *got;
                }
            } else if (flag == flag_max_hold_s) {
                got = count_in(10, 3600);
                if (got) {
                    o.params.rule.max_hold = milliseconds{static_cast<long long>(*got) * 1000};
                }
            } else if (flag == flag_exit_limit_sub) {
                got = rupees_in(itm_min_exit_sub_paise, itm_max_exit_sub_paise);
                if (got) {
                    o.params.exit_sub_paise = *got;
                }
            } else if (flag == flag_exit_tries) {
                got = count_in(1, itm_max_exit_tries);
                if (got) {
                    o.params.exit_tries = static_cast<std::uint32_t>(*got);
                }
            } else {  // flag_book_poll_ms
                got = count_in(static_cast<std::uint64_t>(itm_min_book_poll.count()),
                               static_cast<std::uint64_t>(itm_max_book_poll.count()));
                if (got) {
                    o.params.book_poll = milliseconds{static_cast<long long>(*got)};
                }
            }
            if (!got) {
                return fail(DrillArgError::INVALID_VALUE, flag);
            }
        }
        // This tool's defaults where the shared parser's differ.
        if (!exit_time_given) {
            forwarded.push_back("--exit-time=15:15");
            origin.push_back(args.size());
        }
        if (!stale_given) {
            forwarded.push_back("--stale-limit-s=10");
            origin.push_back(args.size());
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
                failure.flag = flag_execute_itm;
            }
            return failure;
        }
        o.base = std::get<CondorOptions>(std::move(parsed));
        if (!o.side) {
            return DrillArgFailure{DrillArgError::INCOMPLETE, args.size(), flag_side};
        }
        if (o.strike_paise == 0) {
            return DrillArgFailure{DrillArgError::INCOMPLETE, args.size(), flag_itm_strike};
        }
        if (!premium_given) {
            return DrillArgFailure{DrillArgError::INCOMPLETE, args.size(), flag_entry_max_premium};
        }
        return o;
    } catch (...) {
        return DrillArgFailure{DrillArgError::OUT_OF_MEMORY, args.size(), {}};
    }
}

std::string_view itm_usage() noexcept
{
    return "usage: live_itm_scalp --side=CALL|PUT --strike=<points> --entry-max-premium=<rupees> "
           "(--dry-run | --execute-itm --auth-id=<id> --rest-base-uri=<https uri> --session-path=<p> "
           "--orders-path=<p> --place-path=<p> --cancel-path=<p>) --tick-size=<rupees> "
           "--dhan-master=<file> --xts-master=<file> --spot-file=<health.json> "
           "--ltp-file=<ltp_snapshot.json> --state-file=<file> [--lots=<1-3, default 1>] "
           "[--product-type=NRML] [--entry-limit-add=<0..2.00, default 0.50>] "
           "[--entry-fill-s=<1..30, default 5>] [--stop-pts=<default 10>] "
           "[--trail-arm-pts=<default 15>] [--trail-pts=<default 10; 0 = none>] "
           "[--target-pts=<default 0 = none>] [--max-hold-s=<10..3600, default 900>] "
           "[--exit-limit-sub=<0.05..5.00, default 0.50>] [--exit-tries=<1..10, default 4>] "
           "[--book-poll-ms=<20..2000, default 100>] [--exit-time=<HH:MM, default 15:15>] "
           "[--stale-limit-s=<s, default 10>] [--LT_KEY=value ...]";
}

namespace {

std::string refusal(std::string_view what, std::string_view kind)
{
    std::string line = "itm refused:";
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

int file_failure(CondorEnvironment& environment, std::string_view file, MasterFileError e)
{
    std::string line = refusal("file_error", to_string(e));
    append_field(line, "file", file);
    environment.err(line);
    return condor_exit_setup_failed;
}

// Snapshot LTP of one security; nullopt when unreadable. `written` gets the
// snapshot's write time.
std::optional<std::uint64_t> snapshot_ltp(CondorEnvironment& environment, std::string_view file,
                                          std::uint64_t security_id, std::uint64_t& written)
{
    auto text = environment.read_file(file);
    if (!std::holds_alternative<std::string>(text)) {
        return std::nullopt;
    }
    const std::optional<LtpSnapshot> snapshot = parse_ltp_snapshot(std::get<std::string>(text));
    if (!snapshot) {
        return std::nullopt;
    }
    written = snapshot->written_utc_ns;
    const auto found = snapshot->ltp_paise.find(security_id);
    if (found == snapshot->ltp_paise.end()) {
        return std::nullopt;
    }
    return found->second;
}

int run_cli(std::span<const std::string_view> args, CondorEnvironment& environment)
{
    auto parsed = parse_itm_arguments(args);
    if (const auto* failure = std::get_if<DrillArgFailure>(&parsed)) {
        std::string line = refusal("argument_error", to_string(failure->kind));
        if (failure->argument < args.size()) {
            append_field(line, "argument", static_cast<std::uint64_t>(failure->argument + 1));
        }
        if (!failure->flag.empty()) {
            append_field(line, "flag", failure->flag);
        }
        environment.err(line);
        environment.err(itm_usage());
        return condor_exit_refused;
    }
    const ItmOptions& itm = std::get<ItmOptions>(parsed);
    const CondorOptions& options = itm.base;
    const ItmSide side = *itm.side;
    if (const auto refused = check_condor_guard(options)) {
        environment.err(refusal("guard", to_string(*refused)));
        environment.err(itm_usage());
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
            if (!phase || *phase != to_string(ItmPhase::FLAT)) {
                environment.err(refusal("state_error", "OPEN_STATE_FOUND"));
                environment.err("itm: the state file shows a run that did not end flat; check the "
                                "dealer terminal, then remove or reset the state file");
                return condor_exit_refused;
            }
        }
    }

    // Masters, once; the day's table around the strike.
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
            environment.err(line);
            return condor_exit_setup_failed;
        }
    }
    auto health = read_with_retry(environment, *options.spot_file);
    if (const auto* e = std::get_if<MasterFileError>(&health)) {
        return file_failure(environment, "SPOT", *e);
    }
    const std::optional<std::uint64_t> spot = parse_spot_from_health_json(std::get<std::string>(health));
    if (!spot || *spot < 100000) {
        environment.err(refusal("spot_error", "SPOT_UNAVAILABLE"));
        return condor_exit_setup_failed;
    }
    // A strike far from spot is a launcher mistake (ITM3 is 150 points in).
    const std::uint64_t gap = *spot > itm.strike_paise ? *spot - itm.strike_paise : itm.strike_paise - *spot;
    if (gap > 100000) {
        environment.err(refusal("argument_error", "STRIKE_FAR_FROM_SPOT"));
        return condor_exit_refused;
    }
    const std::optional<std::string> date = environment.run_date();
    if (!date || !parse_master_date(*date) || date->size() != 10) {
        environment.err(refusal("setup_error", "RUN_DATE_UNAVAILABLE"));
        return condor_exit_setup_failed;
    }
    const OptionType type = side == ItmSide::CALL ? OptionType::CALL : OptionType::PUT;
    const std::optional<std::string> expiry = mapper.nearest_expiry(underlying, type, *date);
    if (!expiry) {
        environment.err(refusal("instrument_error", "EXPIRY_NOT_FOUND"));
        return condor_exit_setup_failed;
    }
    const std::optional<ItmInstrumentTable> table =
        build_itm_instrument_table(mapper, underlying, *expiry, itm.strike_paise, 0, tick);
    const MappedInstrument* m = table ? table->find(itm.strike_paise, side) : nullptr;
    if (m == nullptr) {
        std::string line = refusal("instrument_error", "NOT_FOUND_OR_INVALID");
        append_field(line, "strike", itm.strike_paise / 100);
        environment.err(line);
        return condor_exit_setup_failed;
    }
    const MappedInstrument instrument = *m;

    std::uint64_t written = 0;
    auto ltp_text = read_with_retry(environment, *options.ltp_file);
    if (const auto* e = std::get_if<MasterFileError>(&ltp_text)) {
        return file_failure(environment, "LTP", *e);
    }
    const std::optional<std::uint64_t> ltp =
        snapshot_ltp(environment, *options.ltp_file, instrument.dhan_security_id, written);
    const std::uint64_t now_ns = environment.utc_now_ns();
    const std::uint64_t age_s = now_ns > written ? (now_ns - written) / 1000000000ULL : 0;
    const bool fresh = written != 0 && age_s <= options.stale_limit_s;
    const std::optional<std::string> statics = source.get(key_place_static_strings);
    const bool product_ok = statics && static_strings_carry_product(*statics, itm.product_type);
    const std::uint64_t quantity = itm.lots * condor_lot_size;
    const ItmExitRule& rule = itm.params.rule;

    std::string head = "itm plan";
    append_field(head, "run", options.dry_run ? "DRY_RUN" : "LIVE");
    append_field(head, "option", to_string(side));
    append_field(head, "strike", itm.strike_paise / 100);
    append_field(head, "expiry", *expiry);
    append_rupees(head, "spot", *spot);
    append_field(head, "lots", itm.lots);
    append_field(head, "qty", quantity);
    append_field(head, "ltp", ltp ? std::string_view{format_paise(*ltp)} : std::string_view{"NONE"});
    if (ltp) {
        append_rupees(head, "buy_limit", itm_entry_limit(*ltp, 0, itm.params.entry_add_paise, tick));
    }
    append_rupees(head, "max_premium", itm.max_premium_paise);
    append_rupees(head, "stop_pts", rule.stop_paise);
    append_rupees(head, "trail_arm_pts", rule.trail_arm_paise);
    append_rupees(head, "trail_pts", rule.trail_paise);
    append_rupees(head, "target_pts", rule.target_paise);
    append_field(head, "max_hold_s", static_cast<std::uint64_t>(rule.max_hold.count() / 1000));
    append_field(head, "exit_minute", static_cast<std::uint64_t>(options.exit_minute));
    append_field(head, "book_poll_ms", static_cast<std::uint64_t>(itm.params.book_poll.count()));
    append_field(head, "product", itm.product_type);
    append_field(head, "product_in_orders", product_ok ? "YES" : "NO");
    append_field(head, "snapshot_age_s", age_s);
    environment.out(head);
    if (options.dry_run) {
        // Times one state-file write (the only disk write before an entry order).
        const auto t0 = std::chrono::steady_clock::now();
        const bool wrote = environment.write_file_atomic(*options.state_file + ".dryrun",
                                                         "{\"phase\":\"FLAT\",\"dry_run\":true}\n");
        const auto us = std::chrono::duration_cast<std::chrono::microseconds>(
                            std::chrono::steady_clock::now() - t0).count();
        std::string line = "itm dry_run=COMPLETE orders=NONE";
        append_field(line, "quoted", ltp ? "YES" : "NO");
        append_field(line, "snapshot_fresh", fresh ? "YES" : "NO");
        append_field(line, "premium_ok", ltp && *ltp <= itm.max_premium_paise ? "YES" : "NO");
        append_field(line, "state_write", wrote ? "OK" : "FAIL");
        append_field(line, "state_write_us", static_cast<std::uint64_t>(us < 0 ? 0 : us));
        environment.out(line);
        return condor_exit_pass;
    }
    if (!product_ok) {
        environment.err(refusal("config_error", "PRODUCT_TYPE_NOT_IN_ORDERS"));
        return condor_exit_setup_failed;
    }
    if (!ltp || !fresh) {
        environment.err(refusal("quote_error", !fresh ? "SNAPSHOT_STALE" : "QUOTE_MISSING"));
        return condor_exit_refused;
    }
    if (*ltp > itm.max_premium_paise) {
        environment.err(refusal("risk_error", "PREMIUM_ABOVE_MAX"));
        return condor_exit_refused;
    }
    const std::string kill_file = source.get(key_kill_switch_file).value_or(std::string{});
    if (kill_switch_active(environment, kill_file)) {
        environment.err(refusal("risk_error", "KILL_SWITCH_ACTIVE"));
        return condor_exit_refused;
    }
    const std::string run_kill_file = source.get(key_run_kill_file).value_or(std::string{});
    if (kill_switch_active(environment, run_kill_file)) {
        environment.err(refusal("risk_error", "RUN_KILL_ACTIVE"));
        return condor_exit_refused;
    }
    const std::optional<std::uint32_t> minute = environment.local_minute();
    if (!minute || *minute < condor_entry_open_minute || *minute >= options.exit_minute) {
        environment.err(refusal("window_error", "OUTSIDE_ENTRY_WINDOW"));
        return condor_exit_refused;
    }

    ItmPlanInputs inputs;
    inputs.rest_base_uri = *options.rest_base_uri;
    inputs.session_path = *options.session_path;
    inputs.orders_path = *options.orders_path;
    inputs.place_path = *options.place_path;
    inputs.cancel_path = *options.cancel_path;
    inputs.tick_paise = tick;
    inputs.state_file = *options.state_file;
    inputs.exit_minute = options.exit_minute;
    inputs.stale_limit_s = options.stale_limit_s;
    inputs.tag_seed = environment.order_tag_seed();
    auto loaded = load_itm_plan(source, inputs, itm.params);
    if (const auto* e = std::get_if<ConfigError>(&loaded)) {
        return config_failure(environment, *e);
    }
    const ItmScalpPlan plan = std::get<ItmScalpPlan>(std::move(loaded));

    auto rest_taken = environment.take_rest_credentials();
    if (const auto* f = std::get_if<DrillCredentialFailure>(&rest_taken)) {
        std::string line = refusal("credential_error", to_string(f->kind));
        append_field(line, "variable", f->variable);
        environment.err(line);
        return condor_exit_setup_failed;
    }
    const DrillRestCredentials credentials = std::get<DrillRestCredentials>(std::move(rest_taken));
    auto made_rest = environment.make_rest_transport(plan.rest);
    if (const auto* e = std::get_if<StartupError>(&made_rest)) {
        std::string line = refusal("startup_error", to_string(e->kind));
        append_field(line, "os_error", static_cast<std::uint64_t>(e->os_error));
        environment.err(line);
        return condor_exit_setup_failed;
    }
    const std::unique_ptr<HttpTransportPort> rest =
        std::get<std::unique_ptr<HttpTransportPort>>(std::move(made_rest));

    DrillClock& clock = environment.clock();
    ItmScalpExecutor executor{plan, *rest, environment};
    if (!executor.login(credentials)) {
        environment.out("itm summary outcome=FAIL error=SESSION");
        return condor_exit_failed;
    }
    // Prices from the snapshot file: LTP only (no bid or ask), on each new write.
    std::uint64_t last_written = 0;
    const auto feed = [&] {
        std::uint64_t w = 0;
        const std::optional<std::uint64_t> price =
            snapshot_ltp(environment, *options.ltp_file, instrument.dhan_security_id, w);
        const std::uint64_t t = environment.utc_now_ns();
        const bool snapshot_fresh = t <= w || t - w <= std::uint64_t{options.stale_limit_s} * 1000000000ULL;
        if (price && snapshot_fresh && w != last_written) {
            last_written = w;
            executor.on_tick(instrument.dhan_security_id, *price, 0, 0, clock.now());
        }
    };
    feed();
    const ItmRefusal refused =
        executor.enter(ItmEntry{side, instrument, itm.lots, itm.max_premium_paise}, clock.now());
    if (refused != ItmRefusal::NONE) {
        std::string line = "itm summary outcome=FAIL";
        append_field(line, "refusal", to_string(refused));
        environment.out(line);
        return refused == ItmRefusal::NOT_SENT ? condor_exit_failed : condor_exit_refused;
    }
    constexpr milliseconds loop_pause{50};
    for (;;) {
        clock.sleep_for(loop_pause);
        feed();
        executor.poll(clock.now());
        const ItmPhase phase = executor.status().phase;
        if (phase == ItmPhase::FLAT || phase == ItmPhase::MANUAL) {
            break;
        }
    }
    const ItmStatus st = executor.status();
    const int code = st.phase == ItmPhase::MANUAL ? condor_exit_manual_action
                     : st.trades > 0              ? condor_exit_pass
                                                  : condor_exit_failed;
    std::string summary = "itm summary";
    append_field(summary, "outcome",
                 code == condor_exit_pass     ? "PASS"
                 : code == condor_exit_failed ? "NOT_FILLED"
                                              : "MANUAL_ACTION_REQUIRED");
    append_field(summary, "trades", static_cast<std::uint64_t>(st.trades));
    append_field(summary, "exit", to_string(st.last_exit));
    append_signed(summary, "realised_paise", st.realised_paise);
    environment.out(summary);
    return code;
}

}  // namespace

int run_itm_cli(std::span<const std::string_view> args, CondorEnvironment& environment) noexcept
{
    try {
        return run_cli(args, environment);
    } catch (...) {
        environment.err("itm refused: error=OUT_OF_MEMORY");
        return condor_exit_setup_failed;
    }
}

}  // namespace live_transport
