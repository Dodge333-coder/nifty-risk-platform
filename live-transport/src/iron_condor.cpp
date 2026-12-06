#include <live_transport/iron_condor.hpp>

#include <algorithm>
#include <limits>
#include <set>
#include <utility>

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
constexpr std::string_view operation_session = "condor_session";
constexpr std::string_view operation_place = "condor_place";
constexpr std::string_view operation_book = "condor_book";
constexpr std::string_view operation_cancel = "condor_cancel";

// 1 to max_digits decimal digits, nothing else.
std::optional<std::uint64_t> parse_digits(std::string_view text, std::size_t max_digits) noexcept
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

// 1..max_master_path_size printable characters.
bool is_valid_file_path(std::string_view path) noexcept
{
    if (path.empty() || path.size() > max_master_path_size) {
        return false;
    }
    for (const char c : path) {
        if (static_cast<unsigned char>(c) < 0x20 || c == 0x7F) {
            return false;
        }
    }
    return true;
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

}  // namespace

// ---------------------------------------------------------------------------
// Pricing
// ---------------------------------------------------------------------------

std::optional<std::uint64_t> condor_atm_strike_paise(std::uint64_t spot_paise) noexcept
{
    if (spot_paise == 0 || spot_paise > condor_max_price_paise * 100) {
        return std::nullopt;
    }
    return (spot_paise + condor_strike_step_paise / 2) / condor_strike_step_paise *
           condor_strike_step_paise;
}

std::uint64_t condor_stop_paise(std::uint64_t fill_paise) noexcept
{
    return (fill_paise * condor_stop_mult_x10 + 5) / 10;  // Half up.
}

std::uint64_t condor_round_up(std::uint64_t paise, std::uint64_t tick) noexcept
{
    if (tick == 0) {
        return paise;
    }
    return (paise + tick - 1) / tick * tick;
}

std::uint64_t condor_round_down(std::uint64_t paise, std::uint64_t tick) noexcept
{
    if (tick == 0) {
        return paise;
    }
    return std::max(paise / tick * tick, tick);
}

std::uint64_t condor_hedge_entry_limit(std::optional<std::uint64_t> ltp_paise,
                                       std::uint64_t cap_paise, std::uint64_t tick) noexcept
{
    const std::uint64_t cap = condor_round_down(cap_paise, tick);
    const std::uint64_t base =
        ltp_paise ? std::min(*ltp_paise + condor_hedge_entry_add_paise, cap) : cap;
    return std::min(condor_round_up(base, tick), cap);
}

std::uint64_t condor_short_entry_limit(std::uint64_t ltp_paise, std::uint64_t tick) noexcept
{
    const std::uint64_t base =
        ltp_paise > condor_short_entry_sub_paise ? ltp_paise - condor_short_entry_sub_paise : 0;
    return condor_round_down(std::max(base, tick), tick);
}

bool condor_reprice_allowed(std::uint64_t first_limit_paise, std::uint64_t new_limit_paise,
                            std::uint64_t max_slip_paise) noexcept
{
    return new_limit_paise + max_slip_paise >= first_limit_paise;
}

std::optional<std::chrono::milliseconds>
load_uncertain_resolve(const ConfigSource& source) noexcept
{
    try {
        const std::optional<std::string> text = source.get(key_uncertain_resolve_ms);
        if (!text) {
            return condor_default_uncertain_resolve;
        }
        const std::optional<std::uint64_t> ms = parse_digits(*text, 5);
        if (!ms || *ms < condor_min_uncertain_resolve_ms || *ms > condor_max_uncertain_resolve_ms) {
            return std::nullopt;
        }
        return std::chrono::milliseconds{static_cast<std::int64_t>(*ms)};
    } catch (...) {
        return std::nullopt;
    }
}

std::uint64_t condor_buyback_limit(std::uint64_t ltp_paise, std::uint64_t fill_paise,
                                   std::uint32_t attempt, std::uint64_t tick) noexcept
{
    std::uint64_t base = 0;
    if (attempt == 0) {
        const std::uint64_t capped = (fill_paise * condor_chase_cap_mult_x10 + 5) / 10;  // Half up.
        base = std::min(ltp_paise + condor_first_chase_add_paise, capped);
    } else {
        base = ltp_paise + condor_next_chase_add_paise;
    }
    return std::min(condor_round_up(std::max(base, tick), tick), condor_max_price_paise);
}

std::uint64_t condor_hedge_exit_limit(std::optional<std::uint64_t> ltp_paise,
                                      std::uint32_t attempt, std::uint64_t tick) noexcept
{
    std::uint64_t base = condor_floor_price_paise;
    if (attempt == 0 && ltp_paise && *ltp_paise > condor_hedge_exit_sub_paise) {
        base = std::max(*ltp_paise - condor_hedge_exit_sub_paise, condor_floor_price_paise);
    }
    return condor_round_down(base, tick);
}

std::optional<std::uint64_t> parse_rupees_paise(std::string_view text) noexcept
{
    const std::size_t dot = text.find('.');
    const std::string_view whole = text.substr(0, dot);
    const std::optional<std::uint64_t> rupees = parse_digits(whole, 9);
    if (!rupees) {
        return std::nullopt;
    }
    std::uint64_t paise = *rupees * 100;
    if (dot == std::string_view::npos) {
        return paise;
    }
    const std::string_view frac = text.substr(dot + 1);
    if (frac.empty() || frac.size() > 15) {
        return std::nullopt;
    }
    for (const char c : frac) {
        if (c < '0' || c > '9') {
            return std::nullopt;
        }
    }
    paise += static_cast<std::uint64_t>(frac[0] - '0') * 10;
    if (frac.size() >= 2) {
        paise += static_cast<std::uint64_t>(frac[1] - '0');
    }
    if (frac.size() >= 3 && frac[2] >= '5') {
        paise += 1;
    }
    return paise;
}

std::optional<std::uint32_t> parse_clock_minute(std::string_view text) noexcept
{
    if (text.size() != 5 || text[2] != ':') {
        return std::nullopt;
    }
    const auto hours = parse_digits(text.substr(0, 2), 2);
    const auto minutes = parse_digits(text.substr(3, 2), 2);
    if (!hours || !minutes || *hours > 23 || *minutes > 59) {
        return std::nullopt;
    }
    return static_cast<std::uint32_t>(*hours * 60 + *minutes);
}

// ---------------------------------------------------------------------------
// Snapshot and state
// ---------------------------------------------------------------------------

std::optional<LtpSnapshot> parse_ltp_snapshot(std::string_view text) noexcept
{
    try {
        LtpSnapshot snapshot;
        const std::string written_path[] = {"written_utc_ns"};
        auto written = read_json_scalar(text, written_path);
        if (std::holds_alternative<JsonPathError>(written)) {
            return std::nullopt;
        }
        const auto written_ns = parse_digits(std::get<std::string>(written), 20);
        if (!written_ns) {
            return std::nullopt;
        }
        snapshot.written_utc_ns = *written_ns;
        const std::string array_path[] = {"instruments"};
        const std::string fields[] = {"security_id", "ltp"};
        auto rows = read_json_object_rows(text, array_path, fields);
        if (std::holds_alternative<JsonPathError>(rows)) {
            return std::nullopt;
        }
        std::set<std::uint64_t> duplicates;
        for (const auto& row : std::get<0>(rows)) {
            if (!row[0] || !row[1]) {
                continue;
            }
            const auto id = parse_digits(*row[0], 18);
            const auto ltp = parse_rupees_paise(*row[1]);
            if (!id || !ltp || *ltp == 0) {
                continue;
            }
            if (!snapshot.ltp_paise.emplace(*id, *ltp).second) {
                duplicates.insert(*id);
            }
        }
        for (const std::uint64_t id : duplicates) {
            snapshot.ltp_paise.erase(id);
        }
        return snapshot;
    } catch (...) {
        return std::nullopt;
    }
}

std::string_view to_string(CondorLegRole v) noexcept
{
    switch (v) {
    case CondorLegRole::HEDGE_CE:
        return "HEDGE_CE";
    case CondorLegRole::HEDGE_PE:
        return "HEDGE_PE";
    case CondorLegRole::SHORT_CE:
        return "SHORT_CE";
    case CondorLegRole::SHORT_PE:
        return "SHORT_PE";
    }
    return "INVALID";
}

std::string_view to_string(CondorPhase v) noexcept
{
    switch (v) {
    case CondorPhase::FLAT:
        return "FLAT";
    case CondorPhase::ENTERING:
        return "ENTERING";
    case CondorPhase::OPEN:
        return "OPEN";
    case CondorPhase::EXITING:
        return "EXITING";
    case CondorPhase::MANUAL:
        return "MANUAL";
    }
    return "INVALID";
}

std::string_view to_string(CondorOutcome v) noexcept
{
    switch (v) {
    case CondorOutcome::PASS:
        return "PASS";
    case CondorOutcome::FAIL:
        return "FAIL";
    case CondorOutcome::MANUAL_ACTION_REQUIRED:
        return "MANUAL_ACTION_REQUIRED";
    }
    return "INVALID";
}

std::string render_condor_state(CondorPhase phase, std::span<const CondorLeg> legs,
                                std::uint64_t updated_utc_ns)
{
    std::string s = "{\"schema\":\"condor_active_state/1\",\"phase\":\"";
    s.append(to_string(phase));
    s.append("\",\"updated_utc_ns\":");
    s.append(std::to_string(updated_utc_ns));
    s.append(",\"legs\":[");
    bool first = true;
    for (const CondorLeg& leg : legs) {
        if (!first) {
            s.push_back(',');
        }
        first = false;
        s.append("{\"role\":\"");
        s.append(to_string(leg.role));
        s.append("\",\"expiry\":\"");
        s.append(leg.instrument.key.expiry_date);
        s.append("\",\"strike_paise\":");
        s.append(std::to_string(leg.instrument.key.strike_paise));
        s.append(",\"option_type\":\"");
        s.append(to_string(leg.instrument.key.type));
        s.append("\",\"xts_instrument_id\":");
        s.append(std::to_string(leg.instrument.xts_instrument_id));
        s.append(",\"dhan_security_id\":");
        s.append(std::to_string(leg.instrument.dhan_security_id));
        s.append(",\"open_qty\":");
        s.append(std::to_string(leg.open_qty));
        s.append(",\"entry_paise\":");
        s.append(std::to_string(leg.entry_paise));
        s.append(",\"stop_paise\":");
        s.append(std::to_string(leg.stop_paise));
        s.push_back('}');
    }
    s.append("]}\n");
    return s;
}

std::optional<std::string> read_condor_state_phase(std::string_view text) noexcept
{
    try {
        const std::string path[] = {"phase"};
        auto phase = read_json_scalar(text, path);
        if (std::holds_alternative<JsonPathError>(phase)) {
            return std::nullopt;
        }
        return std::get<std::string>(std::move(phase));
    } catch (...) {
        return std::nullopt;
    }
}

// ---------------------------------------------------------------------------
// Command line
// ---------------------------------------------------------------------------

std::variant<CondorOptions, DrillArgFailure>
parse_condor_arguments(std::span<const std::string_view> args) noexcept
{
    try {
        CondorOptions o;
        std::set<std::string, std::less<>> seen;
        const std::size_t none = args.size();
        for (std::size_t i = 0; i < args.size(); ++i) {
            const std::string_view arg = args[i];
            const auto refuse = [i](DrillArgError kind, std::string_view flag) {
                return DrillArgFailure{kind, i, flag};
            };
            if (arg == flag_execute_condor || arg == flag_dry_run) {
                bool& set = arg == flag_execute_condor ? o.execute : o.dry_run;
                if (set) {
                    return refuse(DrillArgError::DUPLICATE, arg == flag_execute_condor
                                                                ? flag_execute_condor
                                                                : flag_dry_run);
                }
                set = true;
                continue;
            }
            if (!arg.starts_with("--")) {
                return refuse(DrillArgError::UNKNOWN_ARGUMENT, {});
            }
            const std::size_t eq = arg.find('=');
            const std::string_view name = arg.substr(0, eq);
            if (name == flag_execute_condor || name == flag_dry_run) {
                return refuse(DrillArgError::MALFORMED, {});
            }
            if (name.starts_with("--LT_")) {
                const std::string_view key = name.substr(2);
                if (eq == std::string_view::npos || !is_protocol_identifier(key)) {
                    return refuse(DrillArgError::MALFORMED, {});
                }
                if (key == key_rest_base_uri) {
                    return refuse(DrillArgError::UNKNOWN_ARGUMENT, {});  // Use the named flag.
                }
                if (!seen.emplace(key).second) {
                    return refuse(DrillArgError::DUPLICATE, {});
                }
                o.config.set(std::string{key}, std::string{arg.substr(eq + 1)});
                continue;
            }
            constexpr std::string_view flags[] = {
                flag_auth_id,     flag_rest_base_uri,  flag_session_path,  flag_orders_path,
                flag_place_path,  flag_cancel_path,    flag_tick_size,     flag_dhan_master,
                flag_xts_master,  flag_spot_file,      flag_ltp_file,      flag_state_file,
                flag_hedge_distance, flag_hedge_max_price, flag_exit_time, flag_stale_limit_s,
                flag_hedge_ce_strike, flag_hedge_pe_strike, flag_condor_lots,
                flag_short_reprice_tries, flag_short_max_slip};
            const auto known = std::find(std::begin(flags), std::end(flags), name);
            if (known == std::end(flags)) {
                return refuse(DrillArgError::UNKNOWN_ARGUMENT, {});
            }
            const std::string_view flag = *known;
            if (eq == std::string_view::npos) {
                return refuse(DrillArgError::MALFORMED, flag);
            }
            if (!seen.emplace(flag).second) {
                return refuse(DrillArgError::DUPLICATE, flag);
            }
            const std::string_view value = arg.substr(eq + 1);
            const auto bad = [&] { return refuse(DrillArgError::INVALID_VALUE, flag); };

            if (flag == flag_auth_id) {
                if (!is_valid_auth_id(value)) {
                    return bad();
                }
                o.auth_id = std::string{value};
            } else if (flag == flag_rest_base_uri) {
                if (!std::holds_alternative<Endpoint>(parse_endpoint(value, Scheme::HTTPS)) ||
                    value.find('?') != std::string_view::npos) {
                    return bad();
                }
                o.rest_base_uri = std::string{value};
                o.config.set(std::string{key_rest_base_uri}, std::string{value});
            } else if (flag == flag_session_path || flag == flag_orders_path ||
                       flag == flag_place_path || flag == flag_cancel_path) {
                if (!is_valid_drill_path(value)) {
                    return bad();
                }
                std::optional<std::string>& out = flag == flag_session_path ? o.session_path
                                                  : flag == flag_orders_path ? o.orders_path
                                                  : flag == flag_place_path  ? o.place_path
                                                                             : o.cancel_path;
                out = std::string{value};
            } else if (flag == flag_tick_size) {
                const auto tick = parse_price_paise(value);
                if (!tick || *tick > 10000) {
                    return bad();
                }
                o.tick_paise = *tick;
            } else if (flag == flag_dhan_master || flag == flag_xts_master ||
                       flag == flag_spot_file || flag == flag_ltp_file ||
                       flag == flag_state_file) {
                if (!is_valid_file_path(value)) {
                    return bad();
                }
                std::optional<std::string>& out = flag == flag_dhan_master ? o.dhan_master
                                                  : flag == flag_xts_master ? o.xts_master
                                                  : flag == flag_spot_file  ? o.spot_file
                                                  : flag == flag_ltp_file   ? o.ltp_file
                                                                            : o.state_file;
                out = std::string{value};
            } else if (flag == flag_hedge_distance) {
                const auto points = parse_digits(value, 5);
                if (!points) {
                    return bad();
                }
                const std::uint64_t paise = *points * 100;
                if (paise < condor_min_hedge_distance_paise ||
                    paise > condor_max_hedge_distance_paise ||
                    paise % condor_strike_step_paise != 0) {
                    return bad();
                }
                o.hedge_distance_paise = paise;
            } else if (flag == flag_hedge_max_price) {
                const auto cap = parse_price_paise(value);
                if (!cap || *cap > condor_max_hedge_cap_paise) {
                    return bad();
                }
                o.hedge_cap_paise = *cap;
            } else if (flag == flag_hedge_ce_strike || flag == flag_hedge_pe_strike) {
                const auto points = parse_digits(value, 6);
                if (!points || *points == 0) {
                    return bad();
                }
                const std::uint64_t paise = *points * 100;
                if (paise % condor_strike_step_paise != 0) {
                    return bad();
                }
                (flag == flag_hedge_ce_strike ? o.hedge_ce_strike_paise : o.hedge_pe_strike_paise) =
                    paise;
            } else if (flag == flag_exit_time) {
                const auto minute = parse_clock_minute(value);
                if (!minute || *minute < condor_min_exit_minute ||
                    *minute > condor_max_exit_minute) {
                    return bad();
                }
                o.exit_minute = *minute;
            } else if (flag == flag_condor_lots) {
                const auto lots = parse_digits(value, 1);
                if (!lots || *lots < condor_min_lots || *lots > condor_max_lots) {
                    return bad();
                }
                o.lots = *lots;
            } else if (flag == flag_short_reprice_tries) {
                const auto tries = parse_digits(value, 1);
                if (!tries || *tries > condor_max_short_reprice_tries) {
                    return bad();
                }
                o.short_reprice_tries = static_cast<std::uint32_t>(*tries);
            } else if (flag == flag_short_max_slip) {
                const auto slip = parse_rupees_paise(value);
                if (!slip || *slip > condor_max_short_max_slip_paise) {
                    return bad();
                }
                o.short_max_slip_paise = *slip;
            } else {  // flag_stale_limit_s
                const auto seconds = parse_digits(value, 4);
                if (!seconds || *seconds < condor_min_stale_limit_s ||
                    *seconds > condor_max_stale_limit_s) {
                    return bad();
                }
                o.stale_limit_s = static_cast<std::uint32_t>(*seconds);
            }
        }
        if (o.execute && o.dry_run) {
            return DrillArgFailure{DrillArgError::INVALID_VALUE, none, flag_dry_run};
        }
        const std::pair<bool, std::string_view> required[] = {
            {o.tick_paise.has_value(), flag_tick_size},
            {o.dhan_master.has_value(), flag_dhan_master},
            {o.xts_master.has_value(), flag_xts_master},
            {o.spot_file.has_value(), flag_spot_file},
            {o.ltp_file.has_value(), flag_ltp_file},
            {o.state_file.has_value(), flag_state_file},
        };
        for (const auto& [given, flag] : required) {
            if (!given) {
                return DrillArgFailure{DrillArgError::INCOMPLETE, none, flag};
            }
        }
        if (!o.dry_run) {
            const std::pair<bool, std::string_view> rest[] = {
                {o.rest_base_uri.has_value(), flag_rest_base_uri},
                {o.session_path.has_value(), flag_session_path},
                {o.orders_path.has_value(), flag_orders_path},
                {o.place_path.has_value(), flag_place_path},
                {o.cancel_path.has_value(), flag_cancel_path},
            };
            for (const auto& [given, flag] : rest) {
                if (!given) {
                    return DrillArgFailure{DrillArgError::INCOMPLETE, none, flag};
                }
            }
        }
        return o;
    } catch (...) {
        return DrillArgFailure{DrillArgError::OUT_OF_MEMORY, args.size(), {}};
    }
}

std::optional<DrillGuardRefusal> check_condor_guard(const CondorOptions& options) noexcept
{
    if (options.dry_run) {
        return std::nullopt;
    }
    if (!options.execute) {
        return DrillGuardRefusal::EXECUTE_FLAG_MISSING;
    }
    if (!options.auth_id || !is_valid_auth_id(*options.auth_id)) {
        return DrillGuardRefusal::AUTH_ID_MISSING;
    }
    return std::nullopt;
}

// ---------------------------------------------------------------------------
// Run
// ---------------------------------------------------------------------------

namespace {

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

// The state of one run. In namespace live_transport (not an anonymous one)
// because CredentialAccess names it as a friend.
class IronCondorRun {
  public:
    IronCondorRun(const CondorPlan& plan, HttpTransportPort& rest,
                  const DrillRestCredentials& credentials, CondorEnvironment& environment)
        : plan_{plan}, rest_{rest}, credentials_{credentials}, env_{environment},
          clock_{environment.clock()}, legs_{plan.legs}, order_plan_{plan.orders}
    {
    }

    CondorOutcome run();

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

    // Each returns false when the run must stop for the operator.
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
    CondorOutcome outcome_{CondorOutcome::FAIL};
};

void IronCondorRun::log(std::string line)
{
    env_.out(line);
}

void IronCondorRun::log_leg_event(std::string_view event, std::size_t leg)
{
    std::string line = "condor";
    append_field(line, "event", event);
    append_field(line, "leg", to_string(legs_[leg].role));
    append_field(line, "open_qty", legs_[leg].open_qty);
    log(std::move(line));
}

void IronCondorRun::persist(CondorPhase phase)
{
    try {
        const std::string text = render_condor_state(phase, legs_, env_.utc_now_ns());
        if (!env_.write_file_atomic(plan_.state_file, text)) {
            env_.err("condor state_error=WRITE_FAILED");
        }
    } catch (...) {
        env_.err("condor state_error=OUT_OF_MEMORY");
    }
}

bool IronCondorRun::flat() const noexcept
{
    return std::all_of(legs_.begin(), legs_.end(),
                       [](const CondorLeg& l) { return l.open_qty == 0; });
}

HttpResult IronCondorRun::send(HttpRequest& request)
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

bool IronCondorRun::login()
{
    HttpRequest request{
        std::string{operation_session}, HttpMethod::POST, plan_.orders.session_target, {}, {}};
    std::optional<SecretString> body =
        HandshakeDrill::compose_session_body(plan_.orders.session_vocabulary, credentials_);
    if (!body) {
        log("condor step=SESSION result=FAIL error=REQUEST_COMPOSITION_FAILED");
        return false;
    }
    request.headers.push_back(HttpHeader{"Content-Type", "application/json"});
    request.body.reserve(body->view().size());
    request.body.append(body->view());
    HttpResult result = rest_.send(request);
    secure_wipe(request.body);
    std::string line = "condor step=SESSION";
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

std::optional<std::string> IronCondorRun::next_tag()
{
    return make_canary_tag(plan_.orders.vocabulary.order.tag_prefix,
                           plan_.tag_seed + tag_counter_++);
}

IronCondorRun::Execution IronCondorRun::place(const OrderSpec& spec)
{
    Execution e;
    const CanaryVocabulary& v = plan_.orders.vocabulary.order;
    std::string line = "condor event=PLACE";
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

bool IronCondorRun::read_book(std::vector<Execution>& executions)
{
    HttpRequest request{
        std::string{operation_book}, HttpMethod::GET, plan_.orders.orders_target, {}, {}};
    HttpResult result = send(request);
    bool ok = result.has_response() && result.response().status == http_ok;
    if (!ok) {
        // LIVE-TR-017: a failed read changes nothing; the last good read stands.
        std::string line = "condor event=BOOK_READ result=FAIL";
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

bool IronCondorRun::settled(const Execution& e, const OrderSpec& spec)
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

void IronCondorRun::cancel(Execution& e)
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
    std::string line = "condor event=CANCEL";
    if (result.has_response()) {
        append_field(line, "http_status", static_cast<std::uint64_t>(result.response().status));
    } else {
        append_field(line, "error", to_string(result.failure()));
    }
    wipe_response(result);
    log(std::move(line));
}

std::vector<IronCondorRun::Execution> IronCondorRun::execute(std::span<const OrderSpec> specs,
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
        std::string line = "condor event=ORDER";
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
void IronCondorRun::resolve_uncertain(std::span<const OrderSpec> specs,
                                      std::vector<Execution>& executions)
{
    const auto report = [&](std::size_t i, std::string_view result,
                            std::optional<std::uint32_t> reads = std::nullopt) {
        const Execution& e = executions[i];
        std::string line = "condor event=UNCERTAIN_RESOLVED";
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
            std::string line = "condor event=UNCERTAIN_RESOLVE";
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

bool IronCondorRun::refresh_quotes()
{
    // The primary (Dhan) first; the backup (XTS market data) only while it is stale.
    if (refresh_quotes_from(plan_.ltp_file)) {
        if (on_backup_) {
            on_backup_ = false;
            log("condor event=FEED_PRIMARY");
        }
        return true;
    }
    if (plan_.ltp_backup_file.empty() || !refresh_quotes_from(plan_.ltp_backup_file)) {
        return false;
    }
    if (!on_backup_) {
        on_backup_ = true;
        log("condor event=FEED_BACKUP");
    }
    return true;
}

bool IronCondorRun::refresh_quotes_from(const std::string& file)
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

std::optional<std::uint64_t> IronCondorRun::ltp(std::size_t leg) const
{
    return ltp_[leg];
}

bool IronCondorRun::buy_back(std::size_t leg)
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
        l.open_qty -= std::min(done[0].filled, l.open_qty);
        persist(CondorPhase::EXITING);
    }
    log_leg_event(l.open_qty == 0 ? "CLOSED" : "NOT_CLOSED", leg);
    return l.open_qty == 0;
}

bool IronCondorRun::sell_hedge(std::size_t leg)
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
        l.open_qty -= std::min(done[0].filled, l.open_qty);
        persist(CondorPhase::EXITING);
    }
    log_leg_event(l.open_qty == 0 ? "CLOSED" : "NOT_CLOSED", leg);
    return l.open_qty == 0;
}

// The short first, then its hedge: the hedge is never sold while the short is
// open.
bool IronCondorRun::close_side(bool call_side)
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

bool IronCondorRun::close_all()
{
    return close_side(true) && close_side(false);
}

bool IronCondorRun::enter()
{
    persist(CondorPhase::ENTERING);
    if (!refresh_quotes() || !ltp(leg_index(CondorLegRole::SHORT_CE)) ||
        !ltp(leg_index(CondorLegRole::SHORT_PE))) {
        log("condor step=ENTRY result=FAIL error=QUOTE_UNAVAILABLE");
        outcome_ = CondorOutcome::FAIL;
        return false;
    }

    // Hedges first (RMS order).
    const std::size_t hedges[] = {leg_index(CondorLegRole::HEDGE_CE),
                                  leg_index(CondorLegRole::HEDGE_PE)};
    std::vector<OrderSpec> specs;
    for (const std::size_t leg : hedges) {
        specs.push_back(OrderSpec{
            leg, true, plan_.quantity,
            condor_hedge_entry_limit(ltp(leg), plan_.hedge_cap_paise, plan_.tick_paise)});
    }
    std::vector<Execution> done = execute(specs, condor_fill_window);
    bool certain = true;
    bool complete = true;
    for (std::size_t i = 0; i < specs.size(); ++i) {
        CondorLeg& l = legs_[specs[i].leg];
        // An uncertain order counts as fully open in the state file.
        l.open_qty = done[i].certain ? done[i].filled : plan_.quantity;
        l.entry_paise = done[i].average_paise.value_or(specs[i].limit_paise);
        certain = certain && done[i].certain;
        complete = complete && done[i].certain && done[i].filled == plan_.quantity;
    }
    persist(CondorPhase::ENTERING);
    if (!certain) {
        log("condor step=HEDGES result=FAIL error=ORDER_UNCERTAIN");
        outcome_ = CondorOutcome::MANUAL_ACTION_REQUIRED;
        return false;
    }
    if (!complete) {
        log("condor step=HEDGES result=FAIL error=NOT_FILLED");
        if (flat()) {
            outcome_ = CondorOutcome::FAIL;
            return false;
        }
        close_all();
        outcome_ = CondorOutcome::MANUAL_ACTION_REQUIRED;
        return false;
    }
    log("condor step=HEDGES result=PASS");

    // Shorts, with fresh quotes.
    if (!refresh_quotes()) {
        log("condor step=SHORTS result=FAIL error=QUOTE_STALE");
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
        std::string line = "condor step=SHORTS result=PASS";
        append_field(line, "leg", to_string(legs_[leg].role));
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
bool IronCondorRun::sell_shorts()
{
    constexpr std::size_t count = 2;
    const std::array<std::size_t, count> shorts{leg_index(CondorLegRole::SHORT_CE),
                                                leg_index(CondorLegRole::SHORT_PE)};
    std::array<std::uint64_t, count> first_limit{};
    std::array<std::uint64_t, count> filled{};
    std::array<std::uint64_t, count> notional{};  // Sum of fill qty x price (paise).
    std::array<std::uint64_t, count> unknown{};   // Qty of an uncertain order.
    bool certain = true;
    for (std::uint32_t round = 0; round <= plan_.short_reprice_tries; ++round) {
        if (round > 0 && !refresh_quotes()) {
            log("condor event=REPRICE result=STOP error=QUOTE_STALE");
            break;
        }
        std::vector<OrderSpec> specs;
        std::vector<std::size_t> slot;
        bool stop = false;
        for (std::size_t k = 0; k < count; ++k) {
            const std::size_t leg = shorts[k];
            const std::uint64_t remaining = plan_.quantity - filled[k];
            if (remaining == 0) {
                continue;
            }
            // The entry checked both shorts' quotes; a quote is never cleared.
            const std::uint64_t limit =
                condor_short_entry_limit(ltp(leg).value_or(0), plan_.tick_paise);
            if (round == 0) {
                first_limit[k] = limit;
            } else {
                std::string line = "condor event=REPRICE";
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
                std::string line = "condor event=PRICE_FALLBACK";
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
            l.stop_paise = condor_stop_paise(l.entry_paise);
        }
        persist(CondorPhase::ENTERING);
        if (!certain) {
            break;
        }
        if (filled[0] == plan_.quantity && filled[1] == plan_.quantity) {
            break;
        }
    }
    if (!certain) {
        log("condor step=SHORTS result=FAIL error=ORDER_UNCERTAIN");
        outcome_ = CondorOutcome::MANUAL_ACTION_REQUIRED;
        return false;
    }
    if (filled[0] != plan_.quantity || filled[1] != plan_.quantity) {
        log("condor step=SHORTS result=FAIL error=NOT_FILLED");
        close_all();
        outcome_ = CondorOutcome::MANUAL_ACTION_REQUIRED;
        return false;
    }
    return true;
}

bool IronCondorRun::hold()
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
            log(minute ? "condor event=TIME_EXIT" : "condor event=TIME_EXIT error=CLOCK_UNAVAILABLE");
            return close_all();
        }
        if (env_.operator_exit_requested()) {
            log("condor event=OPERATOR_EXIT");
            return close_all();
        }
        if (kill_switch_active(env_, plan_.kill_file)) {
            log("condor event=KILL_SWITCH");
            return close_all();
        }
        if (kill_switch_active(env_, plan_.run_kill_file)) {
            log("condor event=RUN_KILL");
            return close_all();
        }
        const bool quotes_fresh = refresh_quotes();
        if (!quotes_fresh && clock_.now() - last_fresh_ > stale_limit) {
            if (!plan_.stale_alert_only) {
                log("condor event=FEED_STALE");
                return close_all();
            }
            if (!stale_alerted_) {
                stale_alerted_ = true;
                log("condor event=FEED_STALE action=ALERT_ONLY stop_loss=BLIND close=MANUAL");
            }
        } else if (quotes_fresh && stale_alerted_) {
            stale_alerted_ = false;
            log("condor event=FEED_RESTORED");
        }
        for (const bool call_side : {true, false}) {
            const std::size_t short_leg =
                leg_index(call_side ? CondorLegRole::SHORT_CE : CondorLegRole::SHORT_PE);
            const CondorLeg& s = legs_[short_leg];
            const std::optional<std::uint64_t> price = ltp(short_leg);
            if (s.open_qty == 0 || !price || *price < s.stop_paise) {
                continue;
            }
            std::string line = "condor event=STOP_LOSS";
            append_field(line, "leg", to_string(s.role));
            append_field(line, "ltp_paise", *price);
            append_field(line, "stop_paise", s.stop_paise);
            log(std::move(line));
            if (!close_side(call_side)) {
                return false;
            }
            persist(flat() ? CondorPhase::FLAT : CondorPhase::OPEN);
        }
    }
}

CondorOutcome IronCondorRun::run()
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

CondorOutcome IronCondor::run(const CondorPlan& plan, HttpTransportPort& rest,
                              const DrillRestCredentials& credentials,
                              CondorEnvironment& environment) noexcept
{
    try {
        IronCondorRun run{plan, rest, credentials, environment};
        return run.run();
    } catch (...) {
        environment.err("condor error=OUT_OF_MEMORY");
        // Orders may already exist: the operator checks the terminal.
        return CondorOutcome::MANUAL_ACTION_REQUIRED;
    }
}

// ---------------------------------------------------------------------------
// Command-line driver
// ---------------------------------------------------------------------------

AtmChoice choose_condor_atm(const InstrumentMapper& mapper, const std::string& underlying,
                            const std::string& expiry, std::uint64_t spot_atm_paise,
                            const LtpSnapshot& snapshot) noexcept
{
    try {
        std::vector<AtmCandidate> candidates;
        const std::uint64_t span = atm_candidate_strikes_each_side * condor_strike_step_paise;
        if (spot_atm_paise <= span) {
            return AtmChoice{spot_atm_paise, false, std::nullopt};
        }
        for (std::uint64_t k = 0; k <= 2 * atm_candidate_strikes_each_side; ++k) {
            const std::uint64_t strike = spot_atm_paise - span + k * condor_strike_step_paise;
            AtmCandidate c{strike, std::nullopt, std::nullopt};
            for (const OptionType type : {OptionType::CALL, OptionType::PUT}) {
                const std::optional<MappedInstrument> m =
                    mapper.resolve(OptionContractKey{underlying, expiry, strike, type});
                if (!m) {
                    continue;
                }
                const auto found = snapshot.ltp_paise.find(m->dhan_security_id);
                if (found != snapshot.ltp_paise.end()) {
                    (type == OptionType::CALL ? c.ce_paise : c.pe_paise) = found->second;
                }
            }
            candidates.push_back(c);
        }
        return choose_atm_strike(spot_atm_paise, candidates);
    } catch (...) {
        return AtmChoice{spot_atm_paise, false, std::nullopt};
    }
}

bool is_valid_condor_file_path(std::string_view path) noexcept
{
    return is_valid_file_path(path);
}

bool kill_switch_active(CondorEnvironment& environment, std::string_view kill_file) noexcept
{
    try {
        if (kill_file.empty()) {
            return false;
        }
        auto text = environment.read_file(kill_file);
        if (!std::holds_alternative<std::string>(text)) {
            return false;
        }
        const std::string path[] = {"date"};
        const auto date = read_json_scalar(std::get<std::string>(text), path);
        const auto today = environment.run_date();
        return std::holds_alternative<std::string>(date) && today && std::get<std::string>(date) == *today;
    } catch (...) {
        return false;
    }
}

std::string_view condor_usage() noexcept
{
    return "usage: live_iron_condor (--dry-run | --execute-condor --auth-id=<id> "
           "--rest-base-uri=<https uri> --session-path=<p> --orders-path=<p> --place-path=<p> "
           "--cancel-path=<p>) --tick-size=<rupees> --dhan-master=<file> --xts-master=<file> "
           "--spot-file=<health.json> --ltp-file=<ltp_snapshot.json> --state-file=<file> "
           "[--hedge-distance=<points, default 1000>] [--hedge-max-price=<rupees, default 3.00>] "
           "[--hedge-ce-strike=<points>] [--hedge-pe-strike=<points>] "
           "[--exit-time=<HH:MM, default 15:00>] [--stale-limit-s=<s, default 60>] "
           "[--lots=<1..5, default 2>] [--short-reprice-tries=<0..5, default 3>] "
           "[--short-max-slip=<rupees 0..20, default 3.00>] "
           "[--LT_STRATEGY_UNCERTAIN_RESOLVE_MS=<5000..60000, default 20000>] "
           "[--LT_KEY=value ...]";
}

namespace {

std::string refusal(std::string_view what, std::string_view kind)
{
    std::string line = "condor refused:";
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

int run_cli(std::span<const std::string_view> args, CondorEnvironment& environment)
{
    auto parsed = parse_condor_arguments(args);
    if (const auto* failure = std::get_if<DrillArgFailure>(&parsed)) {
        std::string line = refusal("argument_error", to_string(failure->kind));
        if (failure->argument < args.size()) {
            append_field(line, "argument", static_cast<std::uint64_t>(failure->argument + 1));
        }
        if (!failure->flag.empty()) {
            append_field(line, "flag", failure->flag);
        }
        environment.err(line);
        environment.err(condor_usage());
        return condor_exit_refused;
    }
    const CondorOptions& options = std::get<CondorOptions>(parsed);
    if (const auto refused = check_condor_guard(options)) {
        environment.err(refusal("guard", to_string(*refused)));
        environment.err(condor_usage());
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
                environment.err("condor: the state file shows a run that did not end flat; check "
                                "the dealer terminal, then remove or reset the state file");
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
    const std::optional<std::string> expiry =
        mapper.nearest_expiry(underlying, OptionType::CALL, *date);
    if (!expiry || mapper.nearest_expiry(underlying, OptionType::PUT, *date) != expiry) {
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
    if (hedge_ce <= *atm || hedge_pe >= *atm || !in_envelope(hedge_ce - *atm) ||
        !in_envelope(*atm - hedge_pe)) {
        environment.err(refusal("argument_error", "HEDGE_STRIKE_OUT_OF_RANGE"));
        return condor_exit_setup_failed;
    }

    CondorPlan plan;
    const struct {
        CondorLegRole role;
        std::uint64_t strike;
        OptionType type;
    } wanted[] = {
        {CondorLegRole::HEDGE_CE, hedge_ce, OptionType::CALL},
        {CondorLegRole::HEDGE_PE, hedge_pe, OptionType::PUT},
        {CondorLegRole::SHORT_CE, *atm, OptionType::CALL},
        {CondorLegRole::SHORT_PE, *atm, OptionType::PUT},
    };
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
    }

    const std::uint64_t now_ns = environment.utc_now_ns();
    const std::uint64_t age_s =
        now_ns > snapshot->written_utc_ns ? (now_ns - snapshot->written_utc_ns) / 1000000000ULL : 0;

    std::string head = "condor plan";
    append_field(head, "mode", options.dry_run ? "DRY_RUN" : "LIVE");
    append_field(head, "expiry", *expiry);
    append_field(head, "spot_paise", *spot);
    append_field(head, "atm_paise", *atm);
    append_field(head, "atm_method", atm_choice.from_prices ? "MIN_CE_PE_GAP" : "SPOT_ROUNDED");
    append_field(head, "spot_atm_paise", *spot_atm);
    if (atm_choice.synthetic_future_paise) {
        append_field(head, "synthetic_future_paise",
                     std::string_view{std::to_string(*atm_choice.synthetic_future_paise)});
    }
    append_field(head, "qty", options.lots * condor_lot_size);
    append_field(head, "snapshot_age_s", age_s);
    append_field(head, "exit_minute", static_cast<std::uint64_t>(options.exit_minute));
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
        std::string line = "condor plan";
        append_field(line, "leg", to_string(leg.role));
        append_field(line, "strike_paise", leg.instrument.key.strike_paise);
        append_field(line, "ltp_paise",
                     quotes[i] ? std::string_view{std::to_string(*quotes[i])}
                               : std::string_view{"NONE"});
        if (is_short(i)) {
            append_field(line, "side", "SELL");
            if (quotes[i]) {
                const std::uint64_t limit = condor_short_entry_limit(*quotes[i], tick);
                append_field(line, "limit_paise", limit);
                append_field(line, "stop_if_filled_at_limit_paise", condor_stop_paise(limit));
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
        std::string line = "condor dry_run=COMPLETE orders=NONE";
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
        environment.err("condor: the account kill switch is active for today; no new entry");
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
        environment.err("condor: the run kill file is active for today; no new entry");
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
    plan.quantity = options.lots * condor_lot_size;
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
        if (!backup.empty() && !is_valid_file_path(backup)) {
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
        std::string line = "condor config";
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

    const CondorOutcome outcome = IronCondor::run(plan, *rest, credentials, environment);
    const int code = outcome == CondorOutcome::PASS   ? condor_exit_pass
                     : outcome == CondorOutcome::FAIL ? condor_exit_failed
                                                      : condor_exit_manual_action;
    std::string summary = "condor summary";
    append_field(summary, "outcome", to_string(outcome));
    environment.out(summary);
    if (code == condor_exit_manual_action) {
        environment.err("condor MANUAL_ACTION_REQUIRED: check every leg and any working order "
                        "on the dealer terminal now; the state file lists the legs");
    }
    return code;
}

}  // namespace

int run_condor_cli(std::span<const std::string_view> args, CondorEnvironment& environment) noexcept
{
    try {
        return run_cli(args, environment);
    } catch (...) {
        environment.err("condor refused: error=OUT_OF_MEMORY");
        return condor_exit_setup_failed;
    }
}

}  // namespace live_transport
