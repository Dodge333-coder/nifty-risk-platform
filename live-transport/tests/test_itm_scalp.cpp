// V6 ITM scalp executor at its offline boundaries: exit rule, limit prices,
// arguments, dry run, one live trade per exit kind through the standalone
// tool, not filled, partial fill, exit retries to MANUAL, an unknown
// placement resolved absent, refusals, and the hot-path latency of the
// executor (decision -> order handed to the transport; tick -> exit order).
// No socket is opened; every value is synthetic.

#include "test_support.hpp"

#include <live_transport/itm_scalp.hpp>

#include <algorithm>
#include <cstdio>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

using namespace live_transport;
using namespace trading_platform::adapters;
using lt_test::check;
using std::chrono::milliseconds;

namespace {

constexpr std::string_view cred_a = "SYNAPP7";
constexpr std::string_view cred_b = "SYNSEC8";
constexpr std::string_view token_value = "TOKSYN9";
constexpr std::string_view session_ok = R"({"result":{"tok":"TOKSYN9"}})";
constexpr std::string_view base_uri = "https://api.example.com/synth";

bool contains(std::string_view text, std::string_view part)
{
    return text.find(part) != std::string_view::npos;
}

void set_vocabularies(MapConfigSource& source)
{
    source.set(std::string{key_drill_session_app_key_field}, "fa");
    source.set(std::string{key_drill_session_secret_field}, "fs");
    source.set(std::string{key_drill_token_path}, "result.tok");
    source.set(std::string{key_drill_auth_header}, "X-Synth-Auth");
    source.set(std::string{key_drill_orders_array_path}, "result");
    source.set("LT_STRATEGY_PLACE_INSTRUMENT_FIELD", "ins");
    source.set("LT_STRATEGY_PLACE_QUANTITY_FIELD", "q");
    source.set("LT_STRATEGY_PLACE_LIMIT_PRICE_FIELD", "px");
    source.set("LT_STRATEGY_PLACE_SIDE_FIELD", "sd");
    source.set("LT_STRATEGY_PLACE_SIDE_BUY_VALUE", "SYN_BUY");
    source.set(std::string{key_strategy_place_side_sell_value}, "SYN_SELL");
    source.set("LT_STRATEGY_PLACE_TAG_FIELD", "tg");
    source.set("LT_STRATEGY_PLACE_STATIC_STRINGS", "seg:SEGA,productType:NRML");
    source.set("LT_STRATEGY_PLACE_ORDER_ID_PATH", "result.oid");
    source.set("LT_STRATEGY_CANCEL_METHOD", "DELETE");
    source.set("LT_STRATEGY_CANCEL_ORDER_ID_PARAM", "oid");
    source.set("LT_STRATEGY_BOOK_TAG_FIELD", "tg");
    source.set("LT_STRATEGY_BOOK_ORDER_ID_FIELD", "oid");
    source.set("LT_STRATEGY_BOOK_STATUS_FIELD", "st");
    source.set("LT_STRATEGY_BOOK_FILLED_FIELD", "fq");
    source.set("LT_STRATEGY_STATUS_OPEN", "S_OPEN");
    source.set("LT_STRATEGY_STATUS_CANCELLED", "S_CXL");
    source.set("LT_STRATEGY_STATUS_REJECTED", "S_REJ");
    source.set("LT_STRATEGY_STATUS_FILLED", "S_FILL");
    source.set("LT_STRATEGY_TAG_PREFIX", "SG");
    source.set("LT_STRATEGY_POLL_INTERVAL_MS", "1000");
    source.set("LT_STRATEGY_STATE_TIMEOUT_MS", "5000");
    source.set(std::string{key_strategy_feed_segment}, "2");
    source.set(std::string{key_strategy_feed_timeout_ms}, "2000");
    source.set(std::string{key_condor_book_price_field}, "ap");
    for (const std::string& prefix :
         {std::string{master_prefix_dhan}, std::string{master_prefix_xts}}) {
        source.set(prefix + "DELIMITER", "COMMA");
        source.set(prefix + "HEADER", "YES");
        source.set(prefix + "COL_ID", "ID");
        source.set(prefix + "COL_UNDERLYING", "SYM");
        source.set(prefix + "COL_KIND", "KIND");
        source.set(prefix + "COL_EXPIRY", "EXP");
        source.set(prefix + "COL_STRIKE", "STRIKE");
        source.set(prefix + "COL_OPTION_TYPE", "OT");
        source.set(prefix + "COL_LOT_SIZE", "LOT");
        source.set(prefix + "COL_TICK_SIZE", "TICK");
        source.set(prefix + "UNDERLYING_VALUE", "UNDX");
        source.set(prefix + "KIND_VALUE", "OPTX");
        source.set(prefix + "CALL_VALUE", "C");
        source.set(prefix + "PUT_VALUE", "P");
    }
}

// Spot 25012.40. ITM3 call 24850 C (631 / 9631); ITM3 put 25150 P (632 / 9632).
const std::string dhan_master = "ID,SYM,KIND,EXP,STRIKE,OT,LOT,TICK\n"
                                "631,UNDX,OPTX,2026-10-13,24850,C,65,0.05\n"
                                "632,UNDX,OPTX,2026-10-13,25150,P,65,0.05\n"
                                "641,UNDX,OPTX,2026-10-20,24850,C,65,0.05\n";
const std::string xts_master = "ID,SYM,KIND,EXP,STRIKE,OT,LOT,TICK\n"
                               "9631,UNDX,OPTX,2026-10-13,24850,C,65,0.05\n"
                               "9632,UNDX,OPTX,2026-10-13,25150,P,65,0.05\n";
const std::string health_json = R"({"status":"running","current_nifty_ltp": 25012.4})";

constexpr std::uint64_t ins_ce = 9631;
constexpr std::uint64_t ins_pe = 9632;
constexpr std::uint64_t sec_ce = 631;
constexpr std::uint64_t sec_pe = 632;

class FakeClock final : public DrillClock {
  public:
    std::chrono::steady_clock::time_point now() noexcept override { return now_; }
    void sleep_for(milliseconds d) noexcept override { now_ += d; }
    void advance(milliseconds d) noexcept { now_ += d; }
    [[nodiscard]] milliseconds elapsed() const noexcept
    {
        return std::chrono::duration_cast<milliseconds>(now_.time_since_epoch());
    }

  private:
    std::chrono::steady_clock::time_point now_{};
};

std::string member_text(std::string_view body, std::string_view name)
{
    const std::string key = "\"" + std::string{name} + "\":";
    std::size_t at = body.find(key);
    if (at == std::string_view::npos) {
        return {};
    }
    at += key.size();
    if (body[at] == '"') {
        const std::size_t end = body.find('"', at + 1);
        return std::string{body.substr(at + 1, end - at - 1)};
    }
    std::size_t end = at;
    while (end < body.size() && body[end] != ',' && body[end] != '}') {
        ++end;
    }
    return std::string{body.substr(at, end - at)};
}

struct VenueOrder {
    std::string tag;
    std::uint64_t oid{0};
    std::uint64_t ins{0};
    bool buy{false};
    std::uint64_t qty{0};
    std::uint64_t limit{0};
    std::string state{"S_OPEN"};
    std::uint64_t filled{0};
    std::uint64_t avg{0};
};

// Fills a crossing limit at the instrument's price at the next book read
// (BUY: limit >= price; SELL: limit <= price). `partial` fills half and stays
// open; `never_fill_sell` leaves every SELL open.
class FakeVenue final : public HttpTransportPort {
  public:
    explicit FakeVenue(FakeClock& clock) : clock_{clock} {}

    HttpResult send(const HttpRequest& request) noexcept override
    {
        try {
            requests.push_back(request.operation);
            if (request.operation == "itm_place") {
                place_seen_at.push_back(std::chrono::steady_clock::now());
            }
            clock_.advance(milliseconds{25});
            if (request.operation == "itm_session") {
                return HttpResponse{200, {}, std::string{session_ok}};
            }
            if (request.operation == "itm_place") {
                return place(request);
            }
            if (request.operation == "itm_cancel") {
                const std::size_t at = request.target.find("oid=");
                const std::uint64_t oid = std::stoull(request.target.substr(at + 4));
                for (VenueOrder& o : orders) {
                    if (o.oid == oid && o.state == "S_OPEN") {
                        o.state = "S_CXL";
                    }
                }
                return HttpResponse{200, {}, "{}"};
            }
            if (request.operation == "itm_book") {
                ++book_reads;
                return book();
            }
        } catch (...) {
        }
        return TransportFailure::NOT_SENT;
    }

    HttpResult place(const HttpRequest& request)
    {
        VenueOrder o;
        o.tag = member_text(request.body, "tg");
        o.ins = std::stoull(member_text(request.body, "ins"));
        o.buy = member_text(request.body, "sd") == "SYN_BUY";
        o.qty = std::stoull(member_text(request.body, "q"));
        o.limit = *parse_rupees_paise(member_text(request.body, "px"));
        if (unknown_place_next) {
            unknown_place_next = false;
            return TransportFailure::OUTCOME_UNKNOWN;  // Never reaches the book.
        }
        o.oid = next_oid++;
        orders.push_back(o);
        return HttpResponse{200, {}, R"({"result":{"oid":)" + std::to_string(o.oid) + "}}"};
    }

    HttpResult book()
    {
        std::string body = R"({"result":[{"tg":"OTHER1","oid":1,"st":"S_OPEN","fq":0,"ap":"0"})";
        for (VenueOrder& o : orders) {
            const bool blocked = never_fill.count(o.ins) != 0 || (!o.buy && never_fill_sell);
            if (o.state == "S_OPEN" && !blocked && o.filled < o.qty) {
                const std::uint64_t p = price.at(o.ins);
                if ((o.buy && o.limit >= p) || (!o.buy && o.limit <= p)) {
                    if (partial && o.buy) {
                        o.filled = o.qty / 2 / 65 * 65;
                    } else {
                        o.filled = o.qty;
                        o.state = "S_FILL";
                    }
                    o.avg = p;
                }
            }
            body += R"(,{"tg":")" + o.tag + R"(","oid":)" + std::to_string(o.oid) +
                    R"(,"st":")" + o.state + R"(","fq":)" + std::to_string(o.filled) +
                    R"(,"ap":")" + format_paise(o.avg) + "\"}";
        }
        return HttpResponse{200, {}, body + "]}"};
    }

    [[nodiscard]] std::int64_t net(std::uint64_t ins) const
    {
        std::int64_t n = 0;
        for (const VenueOrder& o : orders) {
            if (o.ins == ins) {
                n += o.buy ? static_cast<std::int64_t>(o.filled) : -static_cast<std::int64_t>(o.filled);
            }
        }
        return n;
    }

    std::map<std::uint64_t, std::uint64_t> price{{ins_ce, 20000}, {ins_pe, 21000}};
    std::set<std::uint64_t> never_fill;
    bool never_fill_sell{false};
    bool partial{false};
    bool unknown_place_next{false};
    std::vector<VenueOrder> orders;
    std::vector<std::string> requests;
    std::vector<std::chrono::steady_clock::time_point> place_seen_at;
    int book_reads{0};

  private:
    FakeClock& clock_;
    std::uint64_t next_oid{7001};
};

class RestProxy final : public HttpTransportPort {
  public:
    explicit RestProxy(FakeVenue& target) : target_{target} {}
    HttpResult send(const HttpRequest& request) noexcept override { return target_.send(request); }

  private:
    FakeVenue& target_;
};

constexpr std::uint64_t base_utc_ns = 1791300000000000000ULL;

class FakeEnvironment final : public CondorEnvironment {
  public:
    FakeEnvironment() : venue{fake_clock}
    {
        lt_test::set_recommended_limits(config);
        set_vocabularies(config);
        files["syn/dhan.csv"] = dhan_master;
        files["syn/xts.csv"] = xts_master;
        files["syn/health.json"] = health_json;
    }

    const ConfigSource& configuration() noexcept override { return config; }

    std::variant<DrillRestCredentials, DrillCredentialFailure>
    take_rest_credentials() noexcept override
    {
        ++credential_reads;
        return DrillRestCredentials{std::move(*Credential::create(std::string{cred_a})),
                                    std::move(*Credential::create(std::string{cred_b}))};
    }

    std::variant<std::unique_ptr<HttpTransportPort>, StartupError>
    make_rest_transport(const RestConfig& /*config*/) noexcept override
    {
        return std::unique_ptr<HttpTransportPort>{std::make_unique<RestProxy>(venue)};
    }

    std::variant<std::string, MasterFileError> read_file(std::string_view path) noexcept override
    {
        try {
            if (hook) {
                hook(*this);
            }
            if (path == "syn/ltp.json") {
                return snapshot();
            }
            const auto it = files.find(std::string{path});
            if (it == files.end()) {
                return MasterFileError::NOT_FOUND;
            }
            return it->second;
        } catch (...) {
            return MasterFileError::OUT_OF_MEMORY;
        }
    }

    bool write_file_atomic(std::string_view path, std::string_view content) noexcept override
    {
        try {
            files[std::string{path}] = std::string{content};
            return true;
        } catch (...) {
            return false;
        }
    }

    std::optional<std::string> run_date() noexcept override { return std::string{"2026-10-07"}; }
    std::optional<std::uint32_t> local_minute() noexcept override
    {
        return static_cast<std::uint32_t>(start_minute + fake_clock.elapsed().count() / 60000);
    }
    std::uint64_t utc_now_ns() noexcept override
    {
        return base_utc_ns + static_cast<std::uint64_t>(fake_clock.elapsed().count()) * 1000000ULL;
    }
    DrillClock& clock() noexcept override { return fake_clock; }
    bool operator_exit_requested() noexcept override
    {
        return exit_after_orders != 0 && venue.orders.size() >= exit_after_orders;
    }
    std::uint64_t order_tag_seed() noexcept override { return 98765000; }
    void out(std::string_view line) noexcept override { out_lines.emplace_back(line); }
    void err(std::string_view line) noexcept override { err_lines.emplace_back(line); }

    [[nodiscard]] std::string snapshot() const
    {
        const std::uint64_t written = frozen_at_ns.value_or(
            base_utc_ns + static_cast<std::uint64_t>(fake_clock.elapsed().count()) * 1000000ULL);
        std::string s = R"({"schema":"dhan_ltp_snapshot/1","written_utc_ns":)" +
                        std::to_string(written) + R"(,"instruments":[)" +
                        R"({"security_id":13,"exchange_segment":0,"ltp":25012.4})";
        for (const auto& [id, ltp] : ltps) {
            s += R"(,{"security_id":)" + std::to_string(id) + R"(,"ltp":)" + format_paise(ltp) + "}";
        }
        return s + "]}";
    }

    [[nodiscard]] std::string all_output() const
    {
        std::string all;
        for (const std::string& l : out_lines) {
            all += l + "\n";
        }
        for (const std::string& l : err_lines) {
            all += l + "\n";
        }
        return all;
    }

    [[nodiscard]] std::string state() const
    {
        const auto it = files.find("syn/state.json");
        return it == files.end() ? std::string{} : it->second;
    }

    // Moves the option's LTP and venue price together.
    void move(std::uint64_t sec, std::uint64_t ins, std::uint64_t paise)
    {
        ltps[sec] = paise;
        venue.price[ins] = paise;
    }

    FakeClock fake_clock;
    FakeVenue venue;
    MapConfigSource config;
    std::map<std::string, std::string> files;
    std::map<std::uint64_t, std::uint64_t> ltps{{sec_ce, 20000}, {sec_pe, 21000}};
    std::optional<std::uint64_t> frozen_at_ns;
    std::uint32_t start_minute{10 * 60};
    std::vector<std::string> out_lines;
    std::vector<std::string> err_lines;
    int credential_reads{0};
    std::size_t exit_after_orders{0};
    std::function<void(FakeEnvironment&)> hook;
};

std::vector<std::string> common_args(std::string side = "--side=CALL", std::string strike = "--strike=24850")
{
    return {"--tick-size=0.05",          "--dhan-master=syn/dhan.csv", "--xts-master=syn/xts.csv",
            "--spot-file=syn/health.json", "--ltp-file=syn/ltp.json",  "--state-file=syn/state.json",
            "--entry-max-premium=400",   std::move(side),              std::move(strike)};
}

std::vector<std::string> live_args(std::string side = "--side=CALL", std::string strike = "--strike=24850")
{
    std::vector<std::string> a = common_args(std::move(side), std::move(strike));
    for (const std::string& s :
         {std::string{"--execute-itm"}, std::string{"--auth-id=GATE-SYN-089"},
          "--rest-base-uri=" + std::string{base_uri}, std::string{"--session-path=/s"},
          std::string{"--orders-path=/o"}, std::string{"--place-path=/p"},
          std::string{"--cancel-path=/c"}}) {
        a.push_back(s);
    }
    return a;
}

int run_cli(FakeEnvironment& env, const std::vector<std::string>& args)
{
    const std::vector<std::string_view> views{args.begin(), args.end()};
    return run_itm_cli(views, env);
}

void check_no_secrets(const FakeEnvironment& env, std::string_view what)
{
    const std::string all = env.all_output();
    check(!contains(all, token_value) && !contains(all, cred_a) && !contains(all, cred_b) &&
              !contains(all, "GATE-SYN-089") && !contains(all, "9631") && !contains(all, "9632") &&
              !contains(all, "SG98765") && !contains(all, "7001") && !contains(all, "example.com"),
          std::string{what} + ": no credential, token, auth id, id, tag, or host printed");
}

// ---------------------------------------------------------------------------
// Pure
// ---------------------------------------------------------------------------

void test_exit_rule()
{
    const ItmExitRule rule;
    ItmTrail t = itm_trail_start(20000, rule);
    check(t.stop_paise == 19000 && t.peak_paise == 20000 && !t.armed, "rule: E 200 -> stop 190");
    check(itm_on_price(t, rule, 19900, milliseconds{1000}) == ItmExitReason::NONE &&
              itm_on_price(t, rule, 19100, milliseconds{2000}) == ItmExitReason::NONE,
          "rule: 199, 191 hold");
    check(itm_on_price(t, rule, 18990, milliseconds{3000}) == ItmExitReason::STOP, "rule: 189.90 -> STOP");

    t = itm_trail_start(20000, rule);
    check(itm_on_price(t, rule, 21400, milliseconds{1000}) == ItmExitReason::NONE && !t.armed &&
              t.stop_paise == 19000,
          "rule: 214 does not arm the trail (+14 < +15)");
    check(itm_on_price(t, rule, 21500, milliseconds{2000}) == ItmExitReason::NONE && t.armed &&
              t.stop_paise == 20500,
          "rule: 215 arms the trail, stop 205");
    check(itm_on_price(t, rule, 20600, milliseconds{3000}) == ItmExitReason::NONE && t.stop_paise == 20500,
          "rule: the trailing stop never falls");
    check(itm_on_price(t, rule, 20495, milliseconds{4000}) == ItmExitReason::TRAIL, "rule: 204.95 -> TRAIL");

    t = itm_trail_start(20000, rule);
    check(itm_on_price(t, rule, 20100, milliseconds{899999}) == ItmExitReason::NONE &&
              itm_on_price(t, rule, 20100, milliseconds{900000}) == ItmExitReason::TIME,
          "rule: max hold 900 s -> TIME");

    ItmExitRule target = rule;
    target.target_paise = 2000;
    t = itm_trail_start(20000, target);
    check(itm_on_price(t, target, 21995, milliseconds{1000}) == ItmExitReason::NONE &&
              itm_on_price(t, target, 22000, milliseconds{2000}) == ItmExitReason::TARGET,
          "rule: target +20 -> TARGET");

    ItmExitRule no_trail = rule;
    no_trail.trail_paise = 0;
    t = itm_trail_start(20000, no_trail);
    check(itm_on_price(t, no_trail, 25000, milliseconds{1000}) == ItmExitReason::NONE && !t.armed &&
              itm_on_price(t, no_trail, 19100, milliseconds{2000}) == ItmExitReason::NONE,
          "rule: --trail-pts=0 never trails");
}

void test_limits()
{
    check(itm_entry_limit(20000, 0, 50, 5) == 20050 && itm_entry_limit(20000, 20010, 50, 5) == 20060 &&
              itm_entry_limit(20003, 0, 50, 5) == 20055 && itm_entry_limit(0, 0, 50, 5) == 0,
          "entry: (ask, else LTP) + 0.50 up to the tick");
    check(itm_exit_limit(20195, 0, 50, 5) == 20145 && itm_exit_limit(20195, 1, 50, 5) == 20095 &&
              itm_exit_limit(20195, 2, 50, 5) == 19695 && itm_exit_limit(20195, 3, 50, 5) == 19695 &&
              itm_exit_limit(20193, 0, 50, 5) == 20140 && itm_exit_limit(30, 0, 50, 5) == 5,
          "exit: - 0.50, - 1.00, - 5.00; down to the tick; floor 0.05");
}

void test_arguments()
{
    std::vector<std::string> a = live_args();
    std::vector<std::string_view> v{a.begin(), a.end()};
    const auto r = parse_itm_arguments(v);
    const ItmOptions* o = std::get_if<ItmOptions>(&r);
    check(o != nullptr && o->lots == 1 && o->strike_paise == 2485000 && o->max_premium_paise == 40000 &&
              o->base.execute && o->base.exit_minute == 15 * 60 + 15 && o->base.stale_limit_s == 10 &&
              o->params.entry_add_paise == 50 && o->params.entry_fill == milliseconds{5000} &&
              o->params.exit_sub_paise == 50 && o->params.exit_tries == 4 &&
              o->params.book_poll == milliseconds{100} && o->params.rule.stop_paise == 1000 &&
              o->params.rule.trail_arm_paise == 1500 && o->params.rule.trail_paise == 1000 &&
              o->params.rule.target_paise == 0 && o->params.rule.max_hold == milliseconds{900000},
          "args: defaults (1 lot, 15:15, 10 s, +0.50, 5 s, -0.50, 4 tries, 100 ms, 10/15/10, 900 s)");
    a.push_back("--lots=3");
    a.push_back("--exit-time=15:10");
    a.push_back("--stop-pts=20");
    a.push_back("--target-pts=25.5");
    v.assign(a.begin(), a.end());
    const auto r2 = parse_itm_arguments(v);
    const ItmOptions* o2 = std::get_if<ItmOptions>(&r2);
    check(o2 != nullptr && o2->lots == 3 && o2->base.exit_minute == 15 * 60 + 10 &&
              o2->params.rule.stop_paise == 2000 && o2->params.rule.target_paise == 2550,
          "args: lots 3, exit time, stop, target taken");
    for (const std::string bad :
         {std::string{"--lots=4"}, std::string{"--strike=24875"}, std::string{"--entry-limit-add=2.05"},
          std::string{"--product-type=MIS"}, std::string{"--execute-condor"}, std::string{"--exit-tries=0"},
          std::string{"--book-poll-ms=10"}, std::string{"--max-hold-s=5"}, std::string{"--side=BOTH"},
          std::string{"--entry-fill-s=31"}, std::string{"--entry-max-premium=1"}}) {
        std::vector<std::string> b = live_args();
        b.push_back(bad);
        const std::vector<std::string_view> w{b.begin(), b.end()};
        check(std::holds_alternative<DrillArgFailure>(parse_itm_arguments(w)), "args: refused " + bad);
    }
    std::vector<std::string> c = live_args();
    c.erase(std::find(c.begin(), c.end(), std::string{"--entry-max-premium=400"}));
    const std::vector<std::string_view> w{c.begin(), c.end()};
    check(std::holds_alternative<DrillArgFailure>(parse_itm_arguments(w)), "args: --entry-max-premium required");
}

// ---------------------------------------------------------------------------
// Standalone tool
// ---------------------------------------------------------------------------

void test_dry_run()
{
    FakeEnvironment env;
    std::vector<std::string> a = common_args("--side=PUT", "--strike=25150");
    a.emplace_back("--dry-run");
    a.emplace_back("--lots=2");
    const int code = run_cli(env, a);
    const std::string all = env.all_output();
    check(code == condor_exit_pass && env.credential_reads == 0 && env.venue.requests.empty() &&
              contains(all, "itm plan run=DRY_RUN option=PUT strike=25150 expiry=2026-10-13 spot=25012.40 "
                            "lots=2 qty=130 ltp=210.00 buy_limit=210.50 max_premium=400.00 stop_pts=10.00 "
                            "trail_arm_pts=15.00 trail_pts=10.00 target_pts=0.00 max_hold_s=900 "
                            "exit_minute=915 book_poll_ms=100 product=NRML product_in_orders=YES") &&
              contains(all, "itm dry_run=COMPLETE orders=NONE quoted=YES snapshot_fresh=YES premium_ok=YES "
                            "state_write=OK") &&
              env.state().empty(),
          "dry run: ITM put 2 lots, BUY at LTP + 0.50, NRML; nothing sent, state file untouched");
}

void test_cli_kill_switch()
{
    FakeEnvironment env;
    env.config.set("LT_KILL_SWITCH_FILE", "syn/kill.json");
    env.hook = [](FakeEnvironment& e) {
        if (!e.venue.orders.empty() && e.venue.orders[0].state == "S_FILL" && e.files.count("syn/kill.json") == 0) {
            e.files["syn/kill.json"] = R"({"date":"2026-10-07","reason":"MANUAL"})";
        }
    };
    const int code = run_cli(env, live_args());
    const std::string all = env.all_output();
    check(code == condor_exit_pass && env.venue.orders.size() == 2 && env.venue.orders[0].buy &&
              env.venue.orders[0].qty == 65 && env.venue.orders[0].limit == 20050 &&
              !env.venue.orders[1].buy && env.venue.net(ins_ce) == 0 &&
              contains(all, "itm step=BUY result=PASS option=CALL strike=24850 qty=65 price=200.00 stop=190.00") &&
              contains(all, "itm exit reason=KILL") && contains(all, "itm done reason=KILL qty=65") &&
              read_condor_state_phase(env.state()) == std::string{"FLAT"} &&
              contains(env.state(), "\"tag\":\"SG\"") && contains(env.state(), "\"updated_ist\":\"2026-"),
          "cli: BUY 65 at LTP + 0.50, the kill switch sells it; flat, state FLAT");
    check_no_secrets(env, "cli kill");
}

void test_cli_trail_and_stop()
{
    {
        FakeEnvironment env;
        int step = 0;
        env.hook = [&step](FakeEnvironment& e) {
            if (e.venue.orders.empty() || e.venue.orders[0].state != "S_FILL") {
                return;
            }
            ++step;
            if (step == 3) {
                e.move(sec_ce, ins_ce, 21500);  // +15: trail armed, stop 205
            } else if (step == 6) {
                e.move(sec_ce, ins_ce, 20490);  // Below 205: TRAIL
            }
        };
        const int code = run_cli(env, live_args());
        const std::string all = env.all_output();
        check(code == condor_exit_pass && env.venue.orders.size() == 2 && env.venue.orders[1].limit == 20440 &&
                  env.venue.net(ins_ce) == 0 && contains(all, "itm exit reason=TRAIL price=204.90") &&
                  contains(all, "itm done reason=TRAIL qty=65 pnl_points=4.90 realised_paise=31850"),
              "cli: +15 arms the trail, 204.90 sells at LTP - 0.50 (sold at 204.90: +4.90 pts)");
    }
    {
        FakeEnvironment env;
        int step = 0;
        env.hook = [&step](FakeEnvironment& e) {
            if (!e.venue.orders.empty() && e.venue.orders[0].state == "S_FILL" && ++step == 4) {
                e.move(sec_pe, ins_pe, 20000);  // E 210 -> stop 200
            }
        };
        const int code = run_cli(env, live_args("--side=PUT", "--strike=25150"));
        const std::string all = env.all_output();
        check(code == condor_exit_pass && env.venue.net(ins_pe) == 0 &&
                  contains(all, "itm exit reason=STOP price=200.00") &&
                  contains(all, "itm done reason=STOP qty=65 pnl_points=-10.00"),
              "cli: put stop at E - 10");
    }
    {
        FakeEnvironment env;
        const int code = run_cli(env, live_args());
        check(code == condor_exit_pass && contains(env.all_output(), "itm done reason=TIME"),
              "cli: flat price -> time exit after 900 s");
    }
    {
        FakeEnvironment env;
        env.start_minute = 15 * 60 + 12;
        const int code = run_cli(env, live_args());
        check(code == condor_exit_pass && contains(env.all_output(), "itm done reason=EXIT_TIME"),
              "cli: 15:15 exit time");
    }
    {
        FakeEnvironment env;
        env.exit_after_orders = 1;
        const int code = run_cli(env, live_args());
        check(code == condor_exit_pass && contains(env.all_output(), "itm done reason=KEY"), "cli: x key exits");
    }
    {
        FakeEnvironment env;
        env.hook = [](FakeEnvironment& e) {
            if (!e.venue.orders.empty() && e.venue.orders[0].state == "S_FILL" && !e.frozen_at_ns) {
                e.frozen_at_ns = e.utc_now_ns();
            }
        };
        const int code = run_cli(env, live_args());
        check(code == condor_exit_pass && contains(env.all_output(), "itm done reason=STALE"),
              "cli: snapshot frozen > 10 s -> STALE exit");
    }
    {
        FakeEnvironment env;
        env.config.set("LT_RUN_KILL_FILE", "syn/runkill.json");
        env.hook = [](FakeEnvironment& e) {
            if (!e.venue.orders.empty() && e.venue.orders[0].state == "S_FILL") {
                e.files["syn/runkill.json"] = R"({"date":"2026-10-07"})";
            }
        };
        const int code = run_cli(env, live_args());
        check(code == condor_exit_pass && contains(env.all_output(), "itm done reason=RUN_KILL"),
              "cli: run kill file exits");
    }
}

void test_cli_refusals()
{
    {
        FakeEnvironment env;
        env.venue.never_fill.insert(ins_ce);
        const int code = run_cli(env, live_args());
        check(code == condor_exit_failed && env.venue.orders.size() == 1 && env.venue.orders[0].state == "S_CXL" &&
                  contains(env.all_output(), "itm step=BUY result=FAIL error=NOT_FILLED") &&
                  read_condor_state_phase(env.state()) == std::string{"FLAT"},
              "cli: BUY not filled -> cancelled, nothing held, exit 1, state FLAT");
    }
    {
        FakeEnvironment env;
        std::vector<std::string> a = live_args();
        a[6] = "--entry-max-premium=199.95";
        check(run_cli(env, a) == condor_exit_refused && env.credential_reads == 0 &&
                  contains(env.all_output(), "PREMIUM_ABOVE_MAX"),
              "cli: premium above max -> refused, nothing taken");
    }
    {
        FakeEnvironment env;
        env.files["syn/state.json"] = R"({"phase":"HOLDING"})";
        check(run_cli(env, live_args()) == condor_exit_refused && env.credential_reads == 0,
              "cli: a state file not FLAT refuses a start");
    }
    {
        FakeEnvironment env;
        env.config.set("LT_KILL_SWITCH_FILE", "syn/kill.json");
        env.files["syn/kill.json"] = R"({"date":"2026-10-07","reason":"MANUAL"})";
        check(run_cli(env, live_args()) == condor_exit_refused && env.credential_reads == 0,
              "cli: no entry while the kill switch is active");
    }
    {
        FakeEnvironment env;
        env.frozen_at_ns = base_utc_ns - 20000000000ULL;
        check(run_cli(env, live_args()) == condor_exit_refused && contains(env.all_output(), "SNAPSHOT_STALE"),
              "cli: stale snapshot -> refused");
    }
    {
        FakeEnvironment env;
        env.config.set("LT_STRATEGY_PLACE_STATIC_STRINGS", "seg:SEGA,productType:MIS");
        check(run_cli(env, live_args()) == condor_exit_setup_failed && env.credential_reads == 0 &&
                  contains(env.all_output(), "PRODUCT_TYPE_NOT_IN_ORDERS"),
              "cli: refuses orders without productType:NRML");
    }
    {
        FakeEnvironment env;
        env.start_minute = 9 * 60 + 10;
        check(run_cli(env, live_args()) == condor_exit_refused, "cli: no entry before 09:15");
    }
}

// ---------------------------------------------------------------------------
// Executor (resident use)
// ---------------------------------------------------------------------------

struct Rig {
    FakeEnvironment env;
    std::optional<ItmScalpPlan> plan;
    std::unique_ptr<ItmScalpExecutor> ex;
    MappedInstrument ce;
    MappedInstrument pe;

    Rig()
    {
        env.config.set(std::string{key_rest_base_uri}, std::string{base_uri});
        ItmPlanInputs in;
        in.rest_base_uri = std::string{base_uri};
        in.session_path = "/s";
        in.orders_path = "/o";
        in.place_path = "/p";
        in.cancel_path = "/c";
        in.state_file = "syn/state.json";
        in.tag_seed = 98765000;
        auto loaded = load_itm_plan(env.config, in, ItmScalpParams{});
        check(std::holds_alternative<ItmScalpPlan>(loaded), "rig: plan loads");
        plan.emplace(std::get<ItmScalpPlan>(std::move(loaded)));
        ex = std::make_unique<ItmScalpExecutor>(*plan, env.venue, env);
        auto made = Credential::create(std::string{cred_a});
        auto made2 = Credential::create(std::string{cred_b});
        const DrillRestCredentials creds{std::move(*made), std::move(*made2)};
        check(ex->login(creds), "rig: login");
        ce.key = OptionContractKey{"UNDX", "2026-10-13", 2485000, OptionType::CALL};
        ce.dhan_security_id = sec_ce;
        ce.xts_instrument_id = ins_ce;
        ce.lot_size = 65;
        ce.tick_size_paise = 5;
        pe = ce;
        pe.key.strike_paise = 2515000;
        pe.key.type = OptionType::PUT;
        pe.dhan_security_id = sec_pe;
        pe.xts_instrument_id = ins_pe;
    }

    [[nodiscard]] std::chrono::steady_clock::time_point now() { return env.fake_clock.now(); }
    void tick(std::uint64_t sec, std::uint64_t ltp, std::uint64_t bid = 0, std::uint64_t ask = 0)
    {
        ex->on_tick(sec, ltp, bid, ask, now());
    }
    // Polls every 50 ms for `ms`.
    void run_for(int ms)
    {
        for (int t = 0; t < ms; t += 50) {
            env.fake_clock.advance(milliseconds{50});
            ex->poll(now());
        }
    }
};

void test_executor_latency_and_bid_ask()
{
    Rig rig;
    rig.tick(sec_ce, 20000, 19980, 20020);
    rig.tick(sec_pe, 21000, 20980, 21020);
    const auto t0 = std::chrono::steady_clock::now();
    const ItmRefusal r = rig.ex->enter(ItmEntry{ItmSide::CALL, rig.ce, 2, 40000}, rig.now());
    const auto entry_us = std::chrono::duration_cast<std::chrono::microseconds>(
                              rig.env.venue.place_seen_at.at(0) - t0).count();
    check(r == ItmRefusal::NONE && rig.env.venue.orders.size() == 1 && rig.env.venue.orders[0].limit == 20070 &&
              rig.env.venue.orders[0].qty == 130 && rig.ex->status().phase == ItmPhase::ENTRY_SENT &&
              read_condor_state_phase(rig.env.state()) == std::string{"ENTRY_SENT"},
          "executor: BUY 2 lots at ask + 0.50, state ENTRY_SENT before the fill");
    rig.run_for(200);
    check(rig.ex->status().phase == ItmPhase::HOLDING && rig.ex->status().open_qty == 130 &&
              rig.ex->status().entry_paise == 20000 && rig.env.venue.book_reads <= 3,
          "executor: filled within the first book polls (100 ms), holding 130 at 200.00");
    const int reads_before = rig.env.venue.book_reads;
    rig.run_for(2000);
    rig.tick(sec_ce, 20100, 20090, 20110);
    check(rig.env.venue.book_reads == reads_before, "executor: no book reads while holding");
    rig.env.venue.price[ins_ce] = 18400;
    const auto t1 = std::chrono::steady_clock::now();
    rig.tick(sec_ce, 18500, 18450, 18550);  // bid 184.50 <= 190.00
    const auto exit_us = std::chrono::duration_cast<std::chrono::microseconds>(
                             rig.env.venue.place_seen_at.at(1) - t1).count();
    check(rig.env.venue.orders.size() == 2 && !rig.env.venue.orders[1].buy &&
              rig.env.venue.orders[1].limit == 18400 && rig.ex->status().phase == ItmPhase::EXITING,
          "executor: the stop tick sends the SELL at once at bid - 0.50");
    rig.run_for(300);
    const ItmStatus st = rig.ex->status();
    check(st.phase == ItmPhase::FLAT && st.trades == 1 && st.last_exit == ItmExitReason::STOP &&
              st.realised_paise == -(20000 - 18400) * 130 && rig.env.venue.net(ins_ce) == 0 &&
              rig.ex->exit_code() == condor_exit_pass,
          "executor: flat after the stop; realised (184.00 - 200.00) x 130");
    // A second trade on the same executor and session.
    rig.tick(sec_pe, 21000, 20980, 21020);
    check(rig.ex->enter(ItmEntry{ItmSide::PUT, rig.pe, 1, 40000}, rig.now()) == ItmRefusal::NONE &&
              rig.env.venue.requests[0] == "itm_session" &&
              std::count(rig.env.venue.requests.begin(), rig.env.venue.requests.end(), "itm_session") == 1,
          "executor: next entry on the same session (one login per process)");
    std::printf("itm latency: decision->BUY handed to transport %lld us; tick->SELL handed to transport %lld us\n",
                static_cast<long long>(entry_us), static_cast<long long>(exit_us));
    check(entry_us < 5000 && exit_us < 5000, "executor: hot path under 5 ms in the fake (no network)");
}

void test_executor_partial_and_manual()
{
    {
        Rig rig;
        rig.env.venue.partial = true;
        rig.tick(sec_ce, 20000);
        check(rig.ex->enter(ItmEntry{ItmSide::CALL, rig.ce, 2, 40000}, rig.now()) == ItmRefusal::NONE,
              "partial: entry sent");
        rig.run_for(7000);
        const ItmStatus st = rig.ex->status();
        check(st.phase == ItmPhase::HOLDING && st.open_qty == 65 && rig.env.venue.orders[0].state == "S_CXL" &&
                  contains(rig.env.all_output(), "partial=YES"),
              "partial: 65 of 130 filled, rest cancelled, holding 65");
    }
    {
        Rig rig;
        rig.env.venue.never_fill_sell = true;
        rig.tick(sec_ce, 20000);
        rig.ex->enter(ItmEntry{ItmSide::CALL, rig.ce, 1, 40000}, rig.now());
        rig.run_for(300);
        rig.tick(sec_ce, 18000);
        rig.run_for(60000);
        const ItmStatus st = rig.ex->status();
        std::size_t sells = 0;
        for (const VenueOrder& o : rig.env.venue.orders) {
            sells += o.buy ? 0 : 1;
        }
        check(st.phase == ItmPhase::MANUAL && sells == 4 && rig.ex->exit_code() == condor_exit_manual_action &&
                  read_condor_state_phase(rig.env.state()) == std::string{"MANUAL"} &&
                  rig.env.venue.orders[1].limit == 17950 && rig.env.venue.orders[2].limit == 17900 &&
                  rig.env.venue.orders[3].limit == 17500,
              "manual: 4 SELL tries (-0.50, -1.00, -5.00, -5.00) unfilled -> MANUAL, exit 4");
        rig.tick(sec_pe, 21000);
        check(rig.ex->enter(ItmEntry{ItmSide::PUT, rig.pe, 1, 40000}, rig.now()) == ItmRefusal::MANUAL,
              "manual: no entry after MANUAL");
    }
    {
        Rig rig;
        rig.env.venue.unknown_place_next = true;
        rig.tick(sec_ce, 20000);
        rig.ex->enter(ItmEntry{ItmSide::CALL, rig.ce, 1, 40000}, rig.now());
        rig.run_for(30000);
        check(rig.ex->status().phase == ItmPhase::FLAT && contains(rig.env.all_output(), "result=ABSENT"),
              "uncertain: placement never in the book -> resolved absent, flat");
    }
}

void test_executor_refusals()
{
    Rig rig;
    check(rig.ex->enter(ItmEntry{ItmSide::CALL, rig.ce, 1, 40000}, rig.now()) == ItmRefusal::NO_QUOTE,
          "refuse: no quote");
    rig.tick(sec_ce, 20000);
    check(rig.ex->enter(ItmEntry{ItmSide::CALL, rig.ce, 4, 40000}, rig.now()) == ItmRefusal::LOTS,
          "refuse: 4 lots");
    check(rig.ex->enter(ItmEntry{ItmSide::CALL, rig.ce, 1, 19995}, rig.now()) == ItmRefusal::PREMIUM,
          "refuse: premium above max");
    rig.env.fake_clock.advance(milliseconds{11000});
    check(rig.ex->enter(ItmEntry{ItmSide::CALL, rig.ce, 1, 40000}, rig.now()) == ItmRefusal::STALE_QUOTE,
          "refuse: quote older than 10 s");
    rig.tick(sec_ce, 20000);
    rig.env.config.set("LT_KILL_SWITCH_FILE", "syn/kill.json");
    check(rig.ex->enter(ItmEntry{ItmSide::CALL, rig.ce, 1, 40000}, rig.now()) == ItmRefusal::NONE &&
              rig.ex->enter(ItmEntry{ItmSide::CALL, rig.ce, 1, 40000}, rig.now()) == ItmRefusal::BUSY,
          "refuse: one position at a time");
    check(rig.env.venue.orders.size() == 1, "refuse: refusals send nothing");
}

void test_instrument_table()
{
    MapConfigSource config;
    set_vocabularies(config);
    InstrumentMapper mapper{std::get<MasterFormat>(load_master_format(config, master_prefix_dhan)),
                            std::get<MasterFormat>(load_master_format(config, master_prefix_xts))};
    std::string d = dhan_master;
    std::string x = xts_master;
    for (int k = 24700; k <= 25300; k += 50) {
        if (k == 24850) {
            continue;  // Already in the masters.
        }
        d += std::to_string(700 + k / 50 - 490) + ",UNDX,OPTX,2026-10-13," + std::to_string(k) + ",C,65,0.05\n";
        x += std::to_string(8700 + k / 50 - 490) + ",UNDX,OPTX,2026-10-13," + std::to_string(k) + ",C,65,0.05\n";
    }
    (void)mapper.load_dhan_master(d);
    (void)mapper.load_xts_master(x);
    const auto table = build_itm_instrument_table(mapper, "UNDX", "2026-10-13", 2500000, 5, 5);
    check(table && table->find(2485000, ItmSide::CALL) != nullptr && table->find(2515000, ItmSide::PUT) != nullptr &&
              table->find(2525000, ItmSide::CALL) != nullptr && table->find(2530000, ItmSide::CALL) == nullptr &&
              table->find_security(sec_pe) != nullptr,
          "table: ATM +- 5 strikes loaded once; lookups by strike/side and security id");
}

}  // namespace

int main()
{
    test_exit_rule();
    test_limits();
    test_arguments();
    test_dry_run();
    test_cli_kill_switch();
    test_cli_trail_and_stop();
    test_cli_refusals();
    test_executor_latency_and_bid_ask();
    test_executor_partial_and_manual();
    test_executor_refusals();
    test_instrument_table();
    return lt_test::finish("test_itm_scalp");
}
