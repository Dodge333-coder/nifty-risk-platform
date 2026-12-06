#include <live_transport/v6_live.hpp>

#include <live_transport/strategy_drill.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace live_transport {

using std::chrono::milliseconds;
using trading_platform::adapters::DhanFeedFrame;
using trading_platform::adapters::DhanFeedFrameKind;
using trading_platform::adapters::DhanFeedInstrument;
using trading_platform::adapters::DhanFeedMode;
using trading_platform::adapters::DhanFeedSubscription;
using trading_platform::adapters::HttpTransportPort;

namespace {

// Dhan v2 response codes and sizes (as parsed by the market-data recorder).
constexpr std::uint8_t code_ticker = 2;
constexpr std::uint8_t code_quote = 4;
constexpr std::uint8_t code_oi = 5;
constexpr std::uint8_t code_full = 8;
constexpr std::uint8_t code_disconnect = 50;
constexpr std::size_t header_size = 8;
constexpr std::size_t ltp_offset = 8;
constexpr std::size_t full_oi_offset = 34;
constexpr std::size_t full_depth_offset = 62;
constexpr std::size_t depth_bid_price = 12;
constexpr std::size_t depth_ask_price = 16;
constexpr std::size_t ticker_size = 16;
constexpr std::size_t quote_size = 50;
constexpr std::size_t oi_size = 12;
constexpr std::size_t full_size = 162;

std::uint32_t u32(std::span<const std::uint8_t> b, std::size_t at) noexcept
{
    return static_cast<std::uint32_t>(b[at]) | static_cast<std::uint32_t>(b[at + 1]) << 8 |
           static_cast<std::uint32_t>(b[at + 2]) << 16 | static_cast<std::uint32_t>(b[at + 3]) << 24;
}

double f32(std::span<const std::uint8_t> b, std::size_t at) noexcept
{
    const std::uint32_t bits = u32(b, at);
    float f = 0.0F;
    std::memcpy(&f, &bits, sizeof f);
    return std::isfinite(f) ? static_cast<double>(f) : 0.0;
}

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

void append_number(std::string& out, std::string_view name, double value, int decimals)
{
    char text[64];
    const int n = std::snprintf(text, sizeof text, "%.*f", decimals, value);
    append_field(out, name, std::string_view{text, n > 0 ? static_cast<std::size_t>(n) : 0U});
}

std::uint64_t to_paise(double rupees) noexcept
{
    return rupees > 0.0 ? static_cast<std::uint64_t>(std::llround(rupees * 100.0)) : 0U;
}

// productType:<product> is one item of the place static strings (NRML-only product rule).
bool static_strings_carry_product(std::string_view list, std::string_view product)
{
    const std::string wanted = "productType:" + std::string{product};
    std::size_t start = 0;
    while (start <= list.size()) {
        const std::size_t comma = list.find(',', start);
        if (list.substr(start, comma == std::string_view::npos ? std::string_view::npos : comma - start) == wanted) {
            return true;
        }
        if (comma == std::string_view::npos) {
            break;
        }
        start = comma + 1;
    }
    return false;
}

std::string refusal(std::string_view what, std::string_view kind)
{
    std::string line = "v6 refused:";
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

// Days from 1970-01-01 of a YYYY-MM-DD date (civil calendar); nullopt if malformed.
std::optional<std::int64_t> civil_days(std::string_view d) noexcept
{
    if (d.size() != 10 || d[4] != '-' || d[7] != '-') {
        return std::nullopt;
    }
    auto num = [&](std::size_t at, std::size_t n) -> std::optional<int> {
        int v = 0;
        for (std::size_t i = at; i < at + n; ++i) {
            if (d[i] < '0' || d[i] > '9') {
                return std::nullopt;
            }
            v = v * 10 + (d[i] - '0');
        }
        return v;
    };
    const auto y0 = num(0, 4);
    const auto m = num(5, 2);
    const auto dd = num(8, 2);
    if (!y0 || !m || !dd || *m < 1 || *m > 12 || *dd < 1 || *dd > 31) {
        return std::nullopt;
    }
    const int y = *y0 - (*m <= 2 ? 1 : 0);
    const int era = (y >= 0 ? y : y - 399) / 400;
    const int yoe = y - era * 400;
    const int doy = (153 * (*m + (*m > 2 ? -3 : 9)) + 2) / 5 + *dd - 1;
    const int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return static_cast<std::int64_t>(era) * 146097 + doe - 719468;
}

struct V6Options {
    ItmOptions itm;
    std::string config_file;
    std::string pause_file;
    enum class Expiry : std::uint8_t { OFF, LOG, LIVE } expiry_rule{Expiry::OFF};
    bool expiry_given{false};
    bool shadow{false};
    std::uint32_t strikes_each_side{v6_default_strikes_each_side};
    std::uint32_t index_security_id{v6_default_index_security_id};
};

std::variant<V6Options, DrillArgFailure> parse_v6(std::span<const std::string_view> args)
{
    V6Options o;
    std::string premium = "--entry-max-premium=" + format_paise(v6_default_max_premium_paise);
    bool premium_given = false;
    std::vector<std::string_view> forwarded;
    std::vector<std::string> owned;
    owned.reserve(4);
    std::vector<std::size_t> origin;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view arg = args[i];
        const std::size_t eq = arg.find('=');
        const std::string_view name = arg.substr(0, eq);
        const std::string_view value = eq == std::string_view::npos ? std::string_view{} : arg.substr(eq + 1);
        const auto fail = [&](DrillArgError kind, std::string_view flag) { return DrillArgFailure{kind, i, flag}; };
        // The signal decides side and strike; the executor's own entry flags are not accepted here.
        if (name == flag_side || name == flag_itm_strike || name == flag_entry_max_premium || name == flag_lots ||
            name == flag_execute_itm || name == flag_execute_condor) {
            return fail(DrillArgError::UNKNOWN_ARGUMENT, name);
        }
        auto small = [&](std::uint32_t lo, std::uint32_t hi) -> std::optional<std::uint32_t> {
            if (value.empty() || value.size() > 6 ||
                !std::all_of(value.begin(), value.end(), [](char c) { return c >= '0' && c <= '9'; })) {
                return std::nullopt;
            }
            const auto n = static_cast<std::uint32_t>(std::stoul(std::string{value}));
            return n >= lo && n <= hi ? std::optional<std::uint32_t>{n} : std::nullopt;
        };
        if (name == flag_execute_v6) {
            if (eq != std::string_view::npos) return fail(DrillArgError::MALFORMED, flag_execute_v6);
            forwarded.push_back(flag_execute_itm);
        } else if (name == flag_v6_shadow) {
            // Shadow places no order: the executor's parser sees a dry run (no REST flags needed).
            if (eq != std::string_view::npos || o.shadow) return fail(DrillArgError::MALFORMED, flag_v6_shadow);
            o.shadow = true;
            forwarded.push_back(flag_dry_run);
        } else if (name == flag_v6_config) {
            if (value.empty()) return fail(DrillArgError::MALFORMED, flag_v6_config);
            o.config_file = std::string{value};
            continue;
        } else if (name == flag_v6_expiry_rule) {
            if (o.expiry_given) return fail(DrillArgError::DUPLICATE, flag_v6_expiry_rule);
            o.expiry_given = true;
            if (value == "off") o.expiry_rule = V6Options::Expiry::OFF;
            else if (value == "log") o.expiry_rule = V6Options::Expiry::LOG;
            else if (value == "live") o.expiry_rule = V6Options::Expiry::LIVE;
            else return fail(DrillArgError::INVALID_VALUE, flag_v6_expiry_rule);
            continue;
        } else if (name == flag_v6_pause_file) {
            if (value.empty() || !o.pause_file.empty()) return fail(DrillArgError::MALFORMED, flag_v6_pause_file);
            o.pause_file = std::string{value};
            continue;
        } else if (name == flag_v6_strikes_each_side) {
            const auto n = small(6, 20);
            if (!n) return fail(DrillArgError::INVALID_VALUE, flag_v6_strikes_each_side);
            o.strikes_each_side = *n;
            continue;
        } else if (name == flag_v6_index_security_id) {
            const auto n = small(1, 999999);
            if (!n) return fail(DrillArgError::INVALID_VALUE, flag_v6_index_security_id);
            o.index_security_id = *n;
            continue;
        } else if (name == flag_v6_max_premium) {
            if (premium_given) return fail(DrillArgError::DUPLICATE, flag_v6_max_premium);
            premium_given = true;
            premium = "--entry-max-premium=" + std::string{value};
            continue;
        } else {
            forwarded.push_back(arg);
        }
        origin.push_back(i);
    }
    // The executor's parser checks everything else; side and strike are placeholders (each
    // signal brings its own), the premium cap is V6's.
    owned.push_back(premium);
    owned.emplace_back("--side=CALL");
    owned.emplace_back("--strike=20000");
    for (const std::string& s : owned) {
        forwarded.push_back(s);
        origin.push_back(args.size());
    }
    auto parsed = parse_itm_arguments(forwarded);
    if (auto* f = std::get_if<DrillArgFailure>(&parsed)) {
        DrillArgFailure failure = *f;
        failure.argument = failure.argument < origin.size() ? origin[failure.argument] : args.size();
        if (failure.flag == flag_execute_itm) failure.flag = flag_execute_v6;
        if (failure.flag == flag_entry_max_premium) failure.flag = flag_v6_max_premium;
        return failure;
    }
    o.itm = std::get<ItmOptions>(std::move(parsed));
    if (o.config_file.empty()) {
        return DrillArgFailure{DrillArgError::INCOMPLETE, args.size(), flag_v6_config};
    }
    return o;
}

std::string signal_line(const v6::Signal& s, std::int64_t ist_ms)
{
    std::string line = "v6 signal";
    append_field(line, "side", s.dir > 0 ? "CALL" : "PUT");
    append_number(line, "spot", s.spot, 2);
    append_field(line, "strike", static_cast<std::uint64_t>(s.strike));
    for (std::size_t i = 0; i < v6::feature_count; ++i) {
        append_number(line, v6::feature_names[i], s.features.v[i], 5);
    }
    append_number(line, "score", s.score, 4);
    append_field(line, "confident", s.confident ? "YES" : "NO");
    append_field(line, "tradeable", s.security_id != 0 ? "YES" : "NO");
    append_field(line, "take", s.take ? "YES" : "NO");
    append_field(line, "lots", static_cast<std::uint64_t>(s.lots));
    append_field(line, "ist_ms", static_cast<std::uint64_t>(ist_ms < 0 ? 0 : ist_ms));
    return line;
}

int run(std::span<const std::string_view> args, CondorEnvironment& environment, V6Host& host)
{
    auto parsed = parse_v6(args);
    if (const auto* failure = std::get_if<DrillArgFailure>(&parsed)) {
        std::string line = refusal("argument_error", to_string(failure->kind));
        if (failure->argument < args.size()) {
            append_field(line, "argument", static_cast<std::uint64_t>(failure->argument + 1));
        }
        if (!failure->flag.empty()) {
            append_field(line, "flag", failure->flag);
        }
        environment.err(line);
        environment.err(v6_usage());
        return condor_exit_refused;
    }
    const V6Options& v6o = std::get<V6Options>(parsed);
    const ItmOptions& itm = v6o.itm;
    const CondorOptions& options = itm.base;
    if (v6o.shadow && std::find(args.begin(), args.end(), flag_dry_run) != args.end()) {
        environment.err(refusal("argument_error", "SHADOW_WITH_DRY_RUN"));
        return condor_exit_refused;
    }
    const bool dry_run = options.dry_run && !v6o.shadow;
    const bool live = !options.dry_run;
    if (live) {
        if (const auto refused = check_condor_guard(options)) {
            environment.err(refusal("guard", to_string(*refused)));
            environment.err(v6_usage());
            return condor_exit_refused;
        }
    }
    const LayeredConfigSource source{options.config, environment.configuration()};
    const std::uint64_t tick = *options.tick_paise;

    // V6 config (score pool, trigger, book).
    auto config_text = environment.read_file(v6o.config_file);
    if (const auto* e = std::get_if<MasterFileError>(&config_text)) {
        return file_failure(environment, "V6_CONFIG", *e);
    }
    std::string config_error;
    const std::optional<v6::Config> cfg = v6::parse_config(std::get<std::string>(config_text), config_error);
    if (!cfg) {
        std::string line = refusal("config_error", "V6_CONFIG");
        append_field(line, "detail", config_error);
        environment.err(line);
        return condor_exit_setup_failed;
    }

    // An earlier run that did not end flat blocks the day.
    if (live) {
        auto state = environment.read_file(*options.state_file);
        if (const auto* e = std::get_if<MasterFileError>(&state)) {
            if (*e != MasterFileError::NOT_FOUND) {
                return file_failure(environment, "STATE", *e);
            }
        } else {
            const std::optional<std::string> phase = read_condor_state_phase(std::get<std::string>(state));
            if (!phase || *phase != to_string(ItmPhase::FLAT)) {
                environment.err(refusal("state_error", "OPEN_STATE_FOUND"));
                environment.err("v6: the state file shows a run that did not end flat; check the dealer "
                                "terminal, then remove or reset the state file");
                return condor_exit_refused;
            }
        }
    }

    // Masters once; the day's table around the money.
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
    auto health = environment.read_file(*options.spot_file);
    if (const auto* e = std::get_if<MasterFileError>(&health)) {
        return file_failure(environment, "SPOT", *e);
    }
    const std::optional<std::uint64_t> spot = parse_spot_from_health_json(std::get<std::string>(health));
    if (!spot || *spot < 100000) {
        environment.err(refusal("spot_error", "SPOT_UNAVAILABLE"));
        return condor_exit_setup_failed;
    }
    const std::optional<std::string> date = environment.run_date();
    if (!date || !civil_days(*date)) {
        environment.err(refusal("setup_error", "RUN_DATE_UNAVAILABLE"));
        return condor_exit_setup_failed;
    }
    const std::optional<std::string> expiry = mapper.nearest_expiry(underlying, OptionType::CALL, *date);
    const std::optional<std::int64_t> expiry_days = expiry ? civil_days(*expiry) : std::nullopt;
    if (!expiry || !expiry_days || *expiry_days < *civil_days(*date)) {
        environment.err(refusal("instrument_error", "EXPIRY_NOT_FOUND"));
        return condor_exit_setup_failed;
    }
    const std::uint64_t step_paise = static_cast<std::uint64_t>(cfg->strike_step) * 100U;
    const std::uint64_t center = (*spot + step_paise / 2) / step_paise * step_paise;
    const std::optional<ItmInstrumentTable> table =
        build_itm_instrument_table(mapper, underlying, *expiry, center, v6o.strikes_each_side, tick);
    if (!table || table->instruments.empty()) {
        environment.err(refusal("instrument_error", "NOT_FOUND_OR_INVALID"));
        return condor_exit_setup_failed;
    }
    std::vector<v6::Instrument> universe;
    for (const MappedInstrument& m : table->instruments) {
        universe.push_back(v6::Instrument{static_cast<std::int32_t>(m.key.strike_paise / 100U),
                                          m.key.type == OptionType::CALL,
                                          static_cast<std::int32_t>(m.dhan_security_id)});
    }
    const auto dte = static_cast<std::int32_t>(*expiry_days - *civil_days(*date));
    v6::SignalEngine engine;
    if (!engine.init(*cfg, universe, dte)) {
        environment.err(refusal("setup_error", "SIGNAL_ENGINE_INIT"));
        return condor_exit_setup_failed;
    }
    const std::optional<std::string> statics = source.get(key_place_static_strings);
    const bool product_ok = statics && static_strings_carry_product(*statics, itm.product_type);

    std::string head = "v6 plan";
    append_field(head, "run", dry_run ? "DRY_RUN" : v6o.shadow ? "SHADOW" : "LIVE");
    append_field(head, "expiry", *expiry);
    append_field(head, "dte", static_cast<std::uint64_t>(dte));
    // The expiry rule acts on expiry day only (dte 0); its orders need a live run (not shadow / dry run).
    const bool expiry_active = v6o.expiry_rule != V6Options::Expiry::OFF && dte == 0;
    append_field(head, "expiry_rule",
                 v6o.expiry_rule == V6Options::Expiry::OFF                ? "OFF"
                 : !expiry_active                                         ? "INACTIVE_NOT_EXPIRY"
                 : v6o.expiry_rule == V6Options::Expiry::LIVE && live && !v6o.shadow ? "LIVE"
                                                                          : "LOG");
    append_field(head, "spot", format_paise(*spot));
    append_field(head, "center", center / 100U);
    append_field(head, "instruments", static_cast<std::uint64_t>(universe.size()));
    append_field(head, "put_lots", static_cast<std::uint64_t>(cfg->put_lots));
    append_field(head, "call_lots", static_cast<std::uint64_t>(cfg->call_lots));
    append_number(head, "cut", cfg->cut, 6);
    append_field(head, "max_losers", static_cast<std::uint64_t>(cfg->max_losers_per_day));
    append_field(head, "max_premium", format_paise(itm.max_premium_paise));
    append_field(head, "stop_pts", format_paise(itm.params.rule.stop_paise));
    append_field(head, "trail_arm_pts", format_paise(itm.params.rule.trail_arm_paise));
    append_field(head, "trail_pts", format_paise(itm.params.rule.trail_paise));
    append_field(head, "max_hold_s", static_cast<std::uint64_t>(itm.params.rule.max_hold.count() / 1000));
    append_field(head, "exit_minute", static_cast<std::uint64_t>(options.exit_minute));
    append_field(head, "product_in_orders", product_ok ? "YES" : "NO");
    environment.out(head);
    if (dry_run) {
        environment.out("v6 dry_run=COMPLETE orders=NONE feed=NONE");
        return condor_exit_pass;
    }
    if (live && !product_ok) {
        environment.err(refusal("config_error", "PRODUCT_TYPE_NOT_IN_ORDERS"));
        return condor_exit_setup_failed;
    }

    // Feed configuration before any credential is taken.
    auto stream = load_stream_config(source, key_dhan_feed_uri);
    if (const auto* e = std::get_if<ConfigError>(&stream)) {
        return config_failure(environment, *e);
    }
    auto vocabulary = load_dhan_vocabulary(source);
    if (const auto* e = std::get_if<ConfigError>(&vocabulary)) {
        return config_failure(environment, *e);
    }
    std::uint8_t option_segment = 0;
    {
        const std::optional<std::string> seg = source.get(key_strategy_feed_segment);
        if (!seg || seg->empty() || seg->size() > 3 ||
            !std::all_of(seg->begin(), seg->end(), [](char c) { return c >= '0' && c <= '9'; }) ||
            std::stoi(*seg) > 255) {
            return config_failure(environment,
                                  ConfigError{ConfigErrorKind::INVALID_VALUE, std::string{key_strategy_feed_segment}});
        }
        option_segment = static_cast<std::uint8_t>(std::stoi(*seg));
    }
    std::vector<DhanFeedSubscription> subscriptions(2);
    subscriptions[0].mode = DhanFeedMode::TICKER;
    subscriptions[0].instruments.push_back(
        DhanFeedInstrument{v6_index_segment, static_cast<std::int32_t>(v6o.index_security_id)});
    subscriptions[1].mode = DhanFeedMode::FULL;
    for (const v6::Instrument& u : universe) {
        subscriptions[1].instruments.push_back(DhanFeedInstrument{option_segment, u.security_id});
    }

    // Orders (live only): plan, credentials, the gateway transport, one login.
    std::optional<ItmScalpPlan> plan;
    std::unique_ptr<HttpTransportPort> rest;
    std::optional<ItmScalpExecutor> executor;
    std::string page_exit_file;  // The run kill file: a page Exit, handled here (not sticky).
    if (live) {
        const std::string kill_file = source.get(key_kill_switch_file).value_or(std::string{});
        if (kill_switch_active(environment, kill_file)) {
            environment.err(refusal("risk_error", "KILL_SWITCH_ACTIVE"));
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
        plan.emplace(std::get<ItmScalpPlan>(std::move(loaded)));
        // The executor would treat the run kill file as the end of the run. For V6 it is the
        // page's Exit button: close the position, keep trading. The loop below handles it.
        page_exit_file = std::move(plan->base.run_kill_file);
        plan->base.run_kill_file.clear();
        auto rest_taken = environment.take_rest_credentials();
        if (const auto* f = std::get_if<DrillCredentialFailure>(&rest_taken)) {
            std::string line = refusal("credential_error", to_string(f->kind));
            append_field(line, "variable", f->variable);
            environment.err(line);
            return condor_exit_setup_failed;
        }
        const DrillRestCredentials credentials = std::get<DrillRestCredentials>(std::move(rest_taken));
        auto made_rest = environment.make_rest_transport(plan->rest);
        if (const auto* e = std::get_if<StartupError>(&made_rest)) {
            std::string line = refusal("startup_error", to_string(e->kind));
            append_field(line, "os_error", static_cast<std::uint64_t>(e->os_error));
            environment.err(line);
            return condor_exit_setup_failed;
        }
        rest = std::get<std::unique_ptr<HttpTransportPort>>(std::move(made_rest));
        executor.emplace(*plan, *rest, environment);
        if (!executor->login(credentials)) {
            environment.out("v6 summary outcome=FAIL error=SESSION");
            return condor_exit_failed;
        }
    }

    auto feed_taken = host.take_feed_credentials();
    if (const auto* f = std::get_if<DrillCredentialFailure>(&feed_taken)) {
        std::string line = refusal("credential_error", to_string(f->kind));
        append_field(line, "variable", f->variable);
        environment.err(line);
        return condor_exit_setup_failed;
    }
    if (!host.open_feed(std::get<StreamConfig>(std::move(stream)), std::get<DhanVocabulary>(std::move(vocabulary)),
                        std::get<WinDhanFeedTransport::Credentials>(std::move(feed_taken)), subscriptions)) {
        environment.err(refusal("startup_error", "FEED_NOT_STARTED"));
        return condor_exit_setup_failed;
    }
    environment.out("v6 feed=STARTED");

    // ---- the day ----
    DrillClock& clock = environment.clock();
    const std::int64_t exit_ms = static_cast<std::int64_t>(options.exit_minute) * 60000;
    const std::int64_t stop_ms = exit_ms + 120000;  // Two minutes for the last exit to finish.
    bool connected = false;
    std::int64_t last_packet_ms = host.ist_ms();
    std::int64_t next_heartbeat = last_packet_ms + v6_heartbeat_ms;
    bool quiet_logged = false;
    std::uint64_t packets = 0, signals = 0, taken = 0;
    std::uint32_t trades_seen = 0, not_filled_seen = 0;
    std::int64_t realised_seen = 0;
    double index_ltp = 0.0;
    bool paused = false;
    std::int64_t next_control_ms = 0;
    std::string handled_exit;  // Content of the last Exit request acted on.
    // Expiry rule state (expiry day only).
    std::unordered_map<std::int32_t, std::size_t> slot_of;
    std::vector<double> last_oi;
    if (expiry_active) {
        last_oi.assign(universe.size(), -1.0);
        for (std::size_t i = 0; i < universe.size(); ++i) slot_of[universe[i].security_id] = i;
    }
    const bool expiry_orders = expiry_active && v6o.expiry_rule == V6Options::Expiry::LIVE && executor.has_value();
    double wall = 0.0;            // Call wall (rupees); 0 = none / not read yet
    double put_wall = 0.0;
    bool wall_done = false;       // Walls read at v6_wall_at_ms
    bool expiry_fired = false;    // The day's call-wall break seen
    bool put_logged = false;
    bool expiry_waiting = false;  // Break seen while a scalp was open
    bool expiry_open = false;     // The expiry trade is the executor's position

    auto on_signal = [&](const v6::Signal& s, std::int64_t now_ms, std::chrono::steady_clock::time_point t0) {
        ++signals;
        environment.out(signal_line(s, now_ms));
        if (!s.take || !executor) {
            return;
        }
        if (paused) {
            environment.out("v6 entry refused=PAUSED");
            return;
        }
        const MappedInstrument* m =
            table->find(static_cast<std::uint64_t>(s.strike) * 100U, s.dir > 0 ? ItmSide::CALL : ItmSide::PUT);
        if (m == nullptr) {
            environment.out("v6 entry refused=NOT_IN_TABLE");
            return;
        }
        const ItmRefusal r = executor->enter(
            ItmEntry{s.dir > 0 ? ItmSide::CALL : ItmSide::PUT, *m, static_cast<std::uint64_t>(s.lots),
                     itm.max_premium_paise},
            clock.now());
        const auto us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
        std::string line = "v6 entry";
        append_field(line, "result", r == ItmRefusal::NONE ? "SENT" : "REFUSED");
        append_field(line, "refusal", to_string(r));
        append_field(line, "tick_to_order_us", static_cast<std::uint64_t>(us < 0 ? 0 : us));
        environment.out(line);
        if (r == ItmRefusal::NONE) {
            ++taken;
            engine.set_busy(true);
        }
    };

    // Expiry wall break: buy ITM calls (v6_wall_* constants), stop on the bid, no trail / target, out at the exit time.
    auto expiry_enter = [&](std::int64_t now_ms, std::chrono::steady_clock::time_point t0) {
        const std::int64_t atm = std::llround(index_ltp / 50.0) * 50;
        const std::int64_t strike = atm - 50 * v6_wall_itm_strikes;
        std::string line = "v6 expiry break";
        append_number(line, "spot", index_ltp, 2);
        append_number(line, "call_wall", wall, 0);
        append_field(line, "strike", static_cast<std::uint64_t>(strike));
        append_field(line, "lots", v6_wall_lots);
        append_field(line, "ist_ms", static_cast<std::uint64_t>(now_ms));
        if (!expiry_orders) {
            expiry_waiting = false;
            append_field(line, "result", "LOGGED");
            environment.out(line);
            return;
        }
        if (paused) {
            expiry_waiting = false;
            append_field(line, "result", "REFUSED_PAUSED");
            environment.out(line);
            return;
        }
        const ItmPhase ph = executor->status().phase;
        if (ph == ItmPhase::MANUAL) {
            expiry_waiting = false;
            append_field(line, "result", "REFUSED_MANUAL");
            environment.out(line);
            return;
        }
        if (ph != ItmPhase::FLAT) {
            if (!expiry_waiting) {
                expiry_waiting = true;
                append_field(line, "result", "WAIT_SCALP_OPEN");
                environment.out(line);
            }
            return;
        }
        expiry_waiting = false;
        const MappedInstrument* m = table->find(static_cast<std::uint64_t>(strike) * 100U, ItmSide::CALL);
        if (m == nullptr) {
            append_field(line, "result", "NOT_IN_TABLE");
            environment.out(line);
            return;
        }
        ItmExitRule rule;
        rule.stop_paise = v6_wall_stop_paise;
        rule.trail_arm_paise = std::numeric_limits<std::uint64_t>::max();
        rule.trail_paise = 0;
        rule.target_paise = 0;
        rule.max_hold = std::chrono::hours{8};  // The exit time ends it.
        const ItmRefusal r =
            executor->enter(ItmEntry{ItmSide::CALL, *m, v6_wall_lots, itm.max_premium_paise, rule}, clock.now());
        const auto us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
        append_field(line, "result", r == ItmRefusal::NONE ? "SENT" : "REFUSED");
        append_field(line, "refusal", to_string(r));
        append_field(line, "tick_to_order_us", static_cast<std::uint64_t>(us < 0 ? 0 : us));
        environment.out(line);
        if (r == ItmRefusal::NONE) {
            ++taken;
            expiry_open = true;
            engine.set_busy(true);  // No scalp while the expiry trade is open.
        }
    };

    for (;;) {
        const std::int64_t now_ms = host.ist_ms();
        bool worked = false;
        for (int i = 0; i < 256; ++i) {
            std::optional<DhanFeedFrame> frame = host.poll_feed();
            if (!frame) {
                break;
            }
            worked = true;
            const auto t0 = std::chrono::steady_clock::now();
            if (frame->kind == DhanFeedFrameKind::CONNECTED) {
                connected = true;
                environment.out("v6 feed=CONNECTED");
                continue;
            }
            if (frame->kind == DhanFeedFrameKind::DISCONNECTED) {
                environment.out("v6 feed=DISCONNECTED (reconnecting)");
                continue;
            }
            if (frame->kind != DhanFeedFrameKind::PACKET) {
                continue;
            }
            std::size_t offset = 0;
            V6Packet p;
            while (next_v6_packet(frame->payload, offset, p)) {
                if (p.kind == V6PacketKind::DISCONNECT) {
                    std::string line = "v6 feed=SERVER_DISCONNECT";
                    append_field(line, "reason", static_cast<std::uint64_t>(p.oi < 0 ? 0 : p.oi));
                    environment.out(line);
                    continue;
                }
                if (p.kind != V6PacketKind::PRICE && p.kind != V6PacketKind::OI) {
                    continue;
                }
                ++packets;
                last_packet_ms = now_ms;
                quiet_logged = false;
                const double nan = std::numeric_limits<double>::quiet_NaN();
                if (p.segment == v6_index_segment && p.security_id == v6o.index_security_id) {
                    if (p.ltp > 0.0) {
                        index_ltp = p.ltp;
                        if (auto s = engine.on_index(now_ms, p.ltp)) on_signal(*s, now_ms, t0);
                        if (wall > 0.0 && !expiry_fired && now_ms <= v6_wall_last_ms &&
                            p.ltp >= wall + v6_wall_break_pts) {
                            expiry_fired = true;
                            expiry_enter(now_ms, t0);
                        }
                        if (put_wall > 0.0 && !put_logged && now_ms <= v6_wall_last_ms &&
                            p.ltp <= put_wall - v6_wall_break_pts) {
                            put_logged = true;  // Downside breaks are logged only (puts did not pay).
                            std::string line = "v6 expiry put_break";
                            append_number(line, "spot", p.ltp, 2);
                            append_number(line, "put_wall", put_wall, 0);
                            append_field(line, "result", "LOGGED_ONLY");
                            environment.out(line);
                        }
                    }
                    continue;
                }
                if (p.segment != option_segment) {
                    continue;
                }
                const auto sid = static_cast<std::int32_t>(p.security_id);
                if (!last_oi.empty() && p.oi >= 0) {
                    const auto it = slot_of.find(sid);
                    if (it != slot_of.end()) last_oi[it->second] = static_cast<double>(p.oi);
                }
                if (auto s = engine.on_option(sid, now_ms, p.bid > 0 ? p.bid : nan, p.ask > 0 ? p.ask : nan,
                                              p.oi >= 0 ? p.oi : nan)) {
                    on_signal(*s, now_ms, t0);
                }
                if (executor && p.kind == V6PacketKind::PRICE) {
                    executor->on_tick(p.security_id, to_paise(p.ltp), to_paise(p.bid), to_paise(p.ask), clock.now());
                }
            }
        }
        if (auto s = engine.on_timer(now_ms)) {
            on_signal(*s, now_ms, std::chrono::steady_clock::now());
        }
        if (expiry_active && !wall_done && now_ms >= v6_wall_at_ms && index_ltp > 0.0) {
            wall_done = true;  // Call wall: most OI above the index; put wall (log only): most OI below.
            double best = 0.0, best_put = 0.0;
            for (std::size_t i = 0; i < universe.size(); ++i) {
                const double k = static_cast<double>(universe[i].strike);
                if (universe[i].call && k > index_ltp && last_oi[i] > best) { best = last_oi[i]; wall = k; }
                if (!universe[i].call && k < index_ltp && last_oi[i] > best_put) { best_put = last_oi[i]; put_wall = k; }
            }
            if (now_ms > v6_wall_last_ms) wall = put_wall = 0.0;  // Started too late for the rule.
            std::string line = "v6 expiry wall";
            append_number(line, "spot", index_ltp, 2);
            append_number(line, "call_wall", wall, 0);
            append_number(line, "call_wall_oi", best, 0);
            append_number(line, "put_wall", put_wall, 0);
            append_number(line, "put_wall_oi", best_put, 0);
            append_field(line, "orders", expiry_orders ? "LIVE" : "LOG");
            environment.out(line);
        }
        if (expiry_waiting) {
            if (now_ms > v6_wall_last_ms) {
                expiry_waiting = false;
                environment.out("v6 expiry break result=DROPPED (scalp still open at the last entry time)");
            } else if (executor->status().phase == ItmPhase::FLAT && index_ltp >= wall + v6_wall_break_pts) {
                expiry_enter(now_ms, std::chrono::steady_clock::now());
            }
        }
        if (now_ms >= next_control_ms) {
            next_control_ms = now_ms + v6_control_check_ms;
            if (!v6o.pause_file.empty() && kill_switch_active(environment, v6o.pause_file) != paused) {
                paused = !paused;
                environment.out(paused ? "v6 entries=PAUSED (page STOP; an open position stays managed)"
                                       : "v6 entries=RESUMED (page START)");
            }
            if (executor && kill_switch_active(environment, page_exit_file)) {
                auto text = environment.read_file(page_exit_file);
                std::string request = std::holds_alternative<std::string>(text) ? std::get<std::string>(text) : std::string{};
                if (request != handled_exit) {
                    handled_exit = std::move(request);
                    std::string line = "v6 page_exit";
                    append_field(line, "phase", to_string(executor->status().phase));
                    environment.out(line);
                    executor->request_exit(ItmExitReason::RUN_KILL, clock.now());
                }
                // Handled: the next Exit press (a later trade) is a new request; trading goes on.
                if (!environment.write_file_atomic(page_exit_file, "{\"date\":\"handled\"}\n")) {
                    environment.out("v6 page_exit_file=NOT_MARKED (Exit stays handled once)");
                }
            }
        }
        if (executor) {
            executor->poll(clock.now());
            const ItmStatus st = executor->status();
            if (st.trades != trades_seen) {
                const std::int64_t pnl = st.realised_paise - realised_seen;
                trades_seen = st.trades;
                realised_seen = st.realised_paise;
                const bool was_expiry = expiry_open;
                if (expiry_open) {
                    expiry_open = false;
                    engine.set_busy(false);  // Not counted in the scalp loser stop.
                } else {
                    engine.on_trade_closed(static_cast<double>(pnl) / 100.0);
                }
                std::string line = "v6 trade_closed";
                append_field(line, "rule", was_expiry ? "EXPIRY" : "SCALP");
                append_field(line, "pnl_rupees_before_charges", format_paise(pnl < 0 ? static_cast<std::uint64_t>(-pnl) : static_cast<std::uint64_t>(pnl)));
                append_field(line, "sign", pnl < 0 ? "LOSS" : "GAIN");
                append_field(line, "losers_today", static_cast<std::uint64_t>(engine.losers()));
                environment.out(line);
            } else if (st.not_filled != not_filled_seen) {
                not_filled_seen = st.not_filled;
                engine.set_busy(false);  // Entry cancelled with nothing filled: not a loser.
                expiry_open = false;
                environment.out("v6 entry_not_filled");
            }
            if (st.phase == ItmPhase::MANUAL) {
                engine.set_busy(true);  // No further entries today.
            }
        }
        if (!quiet_logged && now_ms - last_packet_ms > v6_feed_quiet_ms && now_ms > v6::session_open_ms) {
            quiet_logged = true;
            environment.out("v6 feed=QUIET (no packet for 5 s)");
        }
        if (now_ms >= next_heartbeat) {
            next_heartbeat = now_ms + v6_heartbeat_ms;
            std::string line = "v6 status";
            append_field(line, "connected", connected ? "YES" : "NO");
            append_number(line, "index", index_ltp, 2);
            append_field(line, "packets", packets);
            append_field(line, "signals", signals);
            append_field(line, "entries", taken);
            append_field(line, "paused", paused ? "YES" : "NO");
            if (executor) {
                const ItmStatus st = executor->status();
                append_field(line, "phase", to_string(st.phase));
                append_field(line, "trades", static_cast<std::uint64_t>(st.trades));
            }
            append_field(line, "losers", static_cast<std::uint64_t>(engine.losers()));
            environment.out(line);
        }
        const bool flat = !executor || executor->status().phase == ItmPhase::FLAT ||
                          executor->status().phase == ItmPhase::MANUAL;
        if ((now_ms >= exit_ms && flat) || now_ms >= stop_ms) {
            break;
        }
        if (executor && environment.operator_exit_requested() && flat) {
            environment.out("v6 operator_exit while flat: stopping for the day");
            break;
        }
        if (!worked) {
            host.idle();
        }
    }
    host.close_feed();
    std::string summary = "v6 summary";
    const int code = executor ? executor->exit_code() : condor_exit_pass;
    append_field(summary, "outcome", code == condor_exit_manual_action ? "MANUAL_ACTION_REQUIRED" : "DAY_DONE");
    append_field(summary, "signals", signals);
    append_field(summary, "entries", taken);
    if (executor) {
        const ItmStatus st = executor->status();
        append_field(summary, "trades", static_cast<std::uint64_t>(st.trades));
        append_field(summary, "realised_paise_abs",
                     static_cast<std::uint64_t>(st.realised_paise < 0 ? -st.realised_paise : st.realised_paise));
        append_field(summary, "realised_sign", st.realised_paise < 0 ? "LOSS" : "GAIN");
    }
    environment.out(summary);
    return code;
}

}  // namespace

bool next_v6_packet(std::span<const std::uint8_t> bytes, std::size_t& offset, V6Packet& out) noexcept
{
    if (offset + header_size > bytes.size()) {
        return false;
    }
    const std::span<const std::uint8_t> b = bytes.subspan(offset);
    const std::uint8_t code = b[0];
    const std::size_t length = static_cast<std::size_t>(b[1]) | static_cast<std::size_t>(b[2]) << 8;
    out = V6Packet{};
    out.segment = b[3];
    out.security_id = u32(b, 4);
    if (length < header_size || length > b.size()) {
        out.kind = V6PacketKind::MALFORMED;
        offset = bytes.size();
        return true;
    }
    offset += length;
    switch (code) {
    case code_ticker:
    case code_quote:
        if (length < (code == code_ticker ? ticker_size : quote_size)) {
            out.kind = V6PacketKind::MALFORMED;
            break;
        }
        out.kind = V6PacketKind::PRICE;
        out.ltp = f32(b, ltp_offset);
        break;
    case code_full:
        if (length < full_size) {
            out.kind = V6PacketKind::MALFORMED;
            break;
        }
        out.kind = V6PacketKind::PRICE;
        out.ltp = f32(b, ltp_offset);
        out.oi = static_cast<double>(static_cast<std::int32_t>(u32(b, full_oi_offset)));
        out.bid = f32(b, full_depth_offset + depth_bid_price);
        out.ask = f32(b, full_depth_offset + depth_ask_price);
        break;
    case code_oi:
        if (length < oi_size) {
            out.kind = V6PacketKind::MALFORMED;
            break;
        }
        out.kind = V6PacketKind::OI;
        out.oi = static_cast<double>(static_cast<std::int32_t>(u32(b, ltp_offset)));
        break;
    case code_disconnect:
        out.kind = V6PacketKind::DISCONNECT;
        out.oi = length >= 10 ? static_cast<double>(static_cast<std::uint32_t>(b[8]) | static_cast<std::uint32_t>(b[9]) << 8) : -1.0;
        break;
    default:
        out.kind = V6PacketKind::NONE;
        break;
    }
    if (out.kind == V6PacketKind::MALFORMED) {
        offset = bytes.size();
    }
    return true;
}

std::string_view v6_usage() noexcept
{
    return "usage: live_v6 --v6-config=<v6_config.txt> (--dry-run | --shadow | --execute-v6 --auth-id=<id> "
           "--rest-base-uri=<https uri> --session-path=<p> --orders-path=<p> --place-path=<p> --cancel-path=<p>) "
           "--tick-size=<rupees> --dhan-master=<file> --xts-master=<file> --spot-file=<health.json> "
           "--ltp-file=<ltp_snapshot.json> --state-file=<file> [--max-premium=<rupees, default 500>] "
           "[--strikes-each-side=<6..20, default 12>] [--v6-pause-file=<json>] [--expiry-rule=off|log|live] [--index-security-id=<default 13>] [--entry-limit-add=..] "
           "[--entry-fill-s=..] [--stop-pts=..] [--trail-arm-pts=..] [--trail-pts=..] [--target-pts=..] "
           "[--max-hold-s=..] [--exit-limit-sub=..] [--exit-tries=..] [--book-poll-ms=..] "
           "[--exit-time=<HH:MM, default 15:15>] [--stale-limit-s=<default 10>] [--LT_KEY=value ...]";
}

int run_v6_cli(std::span<const std::string_view> args, CondorEnvironment& environment, V6Host& host) noexcept
{
    try {
        return run(args, environment, host);
    } catch (...) {
        environment.err("v6 refused: error=OUT_OF_MEMORY");
        return condor_exit_setup_failed;
    }
}

}  // namespace live_transport
