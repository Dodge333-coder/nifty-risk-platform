// Gateway test probe at its offline boundaries: strike, arguments, dry run,
// buy then exit on the kill switch / x key / time, not filled, product check.
// No socket is opened; every value is synthetic.

#include "test_support.hpp"

#include <live_transport/long_probe.hpp>

#include <deque>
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

// ---------------------------------------------------------------------------
// Configuration
// ---------------------------------------------------------------------------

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

MapConfigSource full_environment()
{
    MapConfigSource source;
    lt_test::set_recommended_limits(source);
    set_vocabularies(source);
    return source;
}

// Spot 25012.40 -> ATM 25000; hedges 26000 C and 24000 P (1000 points).
const std::string dhan_master = "ID,SYM,KIND,EXP,STRIKE,OT,LOT,TICK\n"
                                "601,UNDX,OPTX,2026-10-13,25000,C,65,0.05\n"
                                "602,UNDX,OPTX,2026-10-13,25000,P,65,0.05\n"
                                "603,UNDX,OPTX,2026-10-13,26000,C,65,0.05\n"
                                "604,UNDX,OPTX,2026-10-13,24000,P,65,0.05\n"
                                "611,UNDX,OPTX,2026-10-20,25000,C,65,0.05\n"
                                "612,UNDX,OPTX,2026-10-20,25000,P,65,0.05\n";
const std::string xts_master = "ID,SYM,KIND,EXP,STRIKE,OT,LOT,TICK\n"
                               "9601,UNDX,OPTX,2026-10-13,25000,C,65,0.05\n"
                               "9602,UNDX,OPTX,2026-10-13,25000,P,65,0.05\n"
                               "9603,UNDX,OPTX,2026-10-13,26000,C,65,0.05\n"
                               "9604,UNDX,OPTX,2026-10-13,24000,P,65,0.05\n";
const std::string health_json = R"({"status":"running","current_nifty_ltp": 25012.4})";

constexpr std::uint64_t ins_short_ce = 9601;
constexpr std::uint64_t ins_short_pe = 9602;
constexpr std::uint64_t ins_hedge_ce = 9603;
constexpr std::uint64_t ins_hedge_pe = 9604;

// ---------------------------------------------------------------------------
// Fakes
// ---------------------------------------------------------------------------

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

// A venue that fills a limit order in full at the instrument's price when the
// limit crosses it (BUY: limit >= price; SELL: limit <= price), at the next
// book read. Instruments in `never_fill` stay open.
class FakeVenue final : public HttpTransportPort {
  public:
    explicit FakeVenue(FakeClock& clock) : clock_{clock} {}

    HttpResult send(const HttpRequest& request) noexcept override
    {
        try {
            requests.push_back(request);
            clock_.advance(milliseconds{25});
            if (request.operation == "probe_session") {
                return HttpResponse{session_status, {}, std::string{session_ok}};
            }
            if (request.operation == "probe_place") {
                return place(request);
            }
            if (request.operation == "probe_cancel") {
                const std::size_t at = request.target.find("oid=");
                const std::uint64_t oid = std::stoull(request.target.substr(at + 4));
                for (VenueOrder& o : orders) {
                    if (o.oid == oid && o.state == "S_OPEN") {
                        o.state = "S_CXL";
                    }
                }
                return HttpResponse{200, {}, "{}"};
            }
            if (request.operation == "probe_book") {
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
        if (unknown_place_for == o.ins) {
            unknown_place_for.reset();
            return TransportFailure::OUTCOME_UNKNOWN;
        }
        o.oid = next_oid++;
        orders.push_back(o);
        return HttpResponse{200, {}, R"({"result":{"oid":)" + std::to_string(o.oid) + "}}"};
    }

    HttpResult book()
    {
        std::string body = R"({"result":[{"tg":"OTHER1","oid":1,"st":"S_OPEN","fq":0,"ap":"0"})";
        for (VenueOrder& o : orders) {
            if (o.state == "S_OPEN" && never_fill.count(o.ins) == 0) {
                const std::uint64_t p = price.at(o.ins);
                if ((o.buy && o.limit >= p) || (!o.buy && o.limit <= p)) {
                    o.state = "S_FILL";
                    o.filled = o.qty;
                    o.avg = p;
                }
            }
            body += R"(,{"tg":")" + o.tag + R"(","oid":)" + std::to_string(o.oid) +
                    R"(,"st":")" + o.state + R"(","fq":)" + std::to_string(o.filled) +
                    R"(,"ap":")" + format_paise(o.avg) + "\"}";
        }
        return HttpResponse{200, {}, body + "]}"};
    }

    [[nodiscard]] std::vector<const VenueOrder*> placed() const
    {
        std::vector<const VenueOrder*> out;
        for (const VenueOrder& o : orders) {
            out.push_back(&o);
        }
        return out;
    }

    // Net position per instrument (BUY +, SELL -).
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

    std::map<std::uint64_t, std::uint64_t> price{
        {ins_short_ce, 10000}, {ins_short_pe, 9000}, {ins_hedge_ce, 150}, {ins_hedge_pe, 160}};
    std::set<std::uint64_t> never_fill;
    std::optional<std::uint64_t> unknown_place_for;
    std::uint16_t session_status{200};
    std::vector<VenueOrder> orders;
    std::vector<HttpRequest> requests;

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

class FakeEnvironment final : public CaptureEnvironment {
  public:
    FakeEnvironment() : venue{fake_clock}
    {
        config = full_environment();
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
        ++transports;
        return std::unique_ptr<HttpTransportPort>{std::make_unique<RestProxy>(venue)};
    }

    std::variant<std::string, MasterFileError> read_file(std::string_view path) noexcept override
    {
        try {
            if (path == "syn/ltp.json") {
                if (ltp_missing) {
                    return MasterFileError::NOT_FOUND;
                }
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
            ++state_writes;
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

    // Snapshot of the shorts' LTPs (hedges are outside the recorder's window
    // unless set), written now or frozen at `frozen_at_ns`.
    [[nodiscard]] std::string snapshot() const
    {
        const std::uint64_t written = frozen_at_ns.value_or(
            base_utc_ns + static_cast<std::uint64_t>(fake_clock.elapsed().count()) * 1000000ULL);
        std::string s = R"({"schema":"dhan_ltp_snapshot/1","written_utc_ns":)" +
                        std::to_string(written) + R"(,"instruments":[)" +
                        R"({"security_id":13,"exchange_segment":0,"ltp":25012.4})";
        for (const auto& [id, ltp] : ltps) {
            s += R"(,{"security_id":)" + std::to_string(id) + R"(,"ltp":)" + format_paise(ltp) +
                 "}";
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

    FakeClock fake_clock;
    FakeVenue venue;
    MapConfigSource config;
    std::map<std::string, std::string> files;
    std::map<std::uint64_t, std::uint64_t> ltps{{601, 10000}, {602, 9000}};
    std::optional<std::uint64_t> frozen_at_ns;
    bool ltp_missing{false};
    std::uint32_t start_minute{14 * 60 + 55};
    std::vector<std::string> out_lines;
    std::vector<std::string> err_lines;
    int credential_reads{0};
    int transports{0};
    int state_writes{0};
    std::size_t exit_after_orders{0};
};

std::vector<std::string> common_args()
{
    return {"--tick-size=0.05",          "--dhan-master=syn/dhan.csv",
            "--xts-master=syn/xts.csv",  "--spot-file=syn/health.json",
            "--ltp-file=syn/ltp.json",   "--state-file=syn/state.json"};
}

std::string g_side = "--side=CALL";

std::vector<std::string> live_args()
{
    std::vector<std::string> a = common_args();
    a.push_back(g_side);
    for (const std::string& s :
         {std::string{"--execute-probe"}, std::string{"--auth-id=GATE-SYN-089"},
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
    return run_probe_cli(views, env);
}

// Runs `hook` before every file read, so a test can move prices or freeze
// the snapshot once the entry exists.
class HookedEnvironment final : public CaptureEnvironment {
  public:
    HookedEnvironment(FakeEnvironment& inner, std::function<void(FakeEnvironment&)> hook)
        : inner_{inner}, hook_{std::move(hook)}
    {
    }
    const ConfigSource& configuration() noexcept override { return inner_.configuration(); }
    std::variant<DrillRestCredentials, DrillCredentialFailure>
    take_rest_credentials() noexcept override
    {
        return inner_.take_rest_credentials();
    }
    std::variant<std::unique_ptr<HttpTransportPort>, StartupError>
    make_rest_transport(const RestConfig& c) noexcept override
    {
        return inner_.make_rest_transport(c);
    }
    std::variant<std::string, MasterFileError> read_file(std::string_view p) noexcept override
    {
        hook_(inner_);
        return inner_.read_file(p);
    }
    bool write_file_atomic(std::string_view p, std::string_view c) noexcept override
    {
        return inner_.write_file_atomic(p, c);
    }
    std::optional<std::string> run_date() noexcept override { return inner_.run_date(); }
    std::optional<std::uint32_t> local_minute() noexcept override { return inner_.local_minute(); }
    std::uint64_t utc_now_ns() noexcept override { return inner_.utc_now_ns(); }
    DrillClock& clock() noexcept override { return inner_.clock(); }
    bool operator_exit_requested() noexcept override
    {
        return inner_.operator_exit_requested();
    }
    std::uint64_t order_tag_seed() noexcept override { return inner_.order_tag_seed(); }
    void out(std::string_view l) noexcept override { inner_.out(l); }
    void err(std::string_view l) noexcept override { inner_.err(l); }

  private:
    FakeEnvironment& inner_;
    std::function<void(FakeEnvironment&)> hook_;
};

int run_hooked(FakeEnvironment& env, std::function<void(FakeEnvironment&)> hook)
{
    HookedEnvironment hooked{env, std::move(hook)};
    const std::vector<std::string> args = live_args();
    const std::vector<std::string_view> views{args.begin(), args.end()};
    return run_probe_cli(views, hooked);
}

std::vector<std::pair<std::uint64_t, bool>> order_sequence(const FakeVenue& v)
{
    std::vector<std::pair<std::uint64_t, bool>> seq;
    for (const VenueOrder& o : v.orders) {
        seq.emplace_back(o.ins, o.buy);
    }
    return seq;
}

void check_no_secrets(const FakeEnvironment& env, std::string_view what)
{
    const std::string all = env.all_output();
    check(!contains(all, token_value) && !contains(all, cred_a) && !contains(all, cred_b) &&
              !contains(all, "GATE-SYN-089") && !contains(all, "9601") &&
              !contains(all, "9604") && !contains(all, "SG98765") && !contains(all, "7001") &&
              !contains(all, "example.com"),
          std::string{what} + ": no credential, token, auth id, id, tag, or host printed");
}

// OTM+1 strikes for ATM 25000: 25050 C (605 / 9605) and 24950 P (606 / 9606).
constexpr std::uint64_t ins_otm_ce = 9605;
constexpr std::uint64_t ins_otm_pe = 9606;

void add_otm_strikes(FakeEnvironment& env)
{
    env.files["syn/dhan.csv"] += "605,UNDX,OPTX,2026-10-13,25050,C,65,0.05\n"
                                 "606,UNDX,OPTX,2026-10-13,24950,P,65,0.05\n";
    env.files["syn/xts.csv"] += "9605,UNDX,OPTX,2026-10-13,25050,C,65,0.05\n"
                                "9606,UNDX,OPTX,2026-10-13,24950,P,65,0.05\n";
    env.venue.price[ins_otm_ce] = 8000;
    env.venue.price[ins_otm_pe] = 7500;
    env.ltps[605] = 8000;
    env.ltps[606] = 7500;
}


// Spot 25012.40: 2% OTM call = 25512.65 -> 25500 C (id 621 / 9621); 2% OTM put
// = 24512.15 -> 24500 P (id 622 / 9622).
constexpr std::uint64_t ins_probe_ce = 9621;
constexpr std::uint64_t ins_probe_pe = 9622;

void add_probe_strikes(FakeEnvironment& env)
{
    env.files["syn/dhan.csv"] += "621,UNDX,OPTX,2026-10-13,25500,C,65,0.05\n"
                                 "622,UNDX,OPTX,2026-10-13,24500,P,65,0.05\n";
    env.files["syn/xts.csv"] += "9621,UNDX,OPTX,2026-10-13,25500,C,65,0.05\n"
                                "9622,UNDX,OPTX,2026-10-13,24500,P,65,0.05\n";
    env.venue.price[ins_probe_ce] = 1200;
    env.venue.price[ins_probe_pe] = 1500;
    env.ltps[621] = 1200;
    env.ltps[622] = 1500;
}

void test_strike_and_arguments()
{
    check(probe_strike_paise(2501240, CaptureSide::CALL, 200) == 2550000 &&
              probe_strike_paise(2501240, CaptureSide::PUT, 200) == 2450000 &&
              probe_strike_paise(2266300, CaptureSide::CALL, 200) == 2310000,
          "strike: spot x (1 +- 2%) rounded to 50 points");
    std::vector<std::string> a = live_args();
    const std::vector<std::string_view> v{a.begin(), a.end()};
    const auto r = parse_probe_arguments(v);
    check(std::holds_alternative<ProbeOptions>(r) && std::get<ProbeOptions>(r).lots == 1 &&
              std::get<ProbeOptions>(r).otm_bp == 200 && std::get<ProbeOptions>(r).base.execute,
          "args: defaults 1 lot, 2%; --execute-probe arms");
    for (const std::string bad : {std::string{"--lots=3"}, std::string{"--otm-bp=0"},
                                  std::string{"--product-type=MIS"}, std::string{"--execute-condor"}}) {
        std::vector<std::string> b = live_args();
        b.push_back(bad);
        const std::vector<std::string_view> w{b.begin(), b.end()};
        check(std::holds_alternative<DrillArgFailure>(parse_probe_arguments(w)), "args: refused " + bad);
    }
}

void test_dry_run()
{
    g_side = "--side=CALL";
    FakeEnvironment env;
    add_probe_strikes(env);
    std::vector<std::string> a = common_args();
    a.emplace_back("--dry-run");
    a.emplace_back("--side=PUT");
    const int code = run_cli(env, a);
    const std::string all = env.all_output();
    check(code == condor_exit_pass && env.credential_reads == 0 && env.venue.requests.empty() &&
              contains(all, "probe plan side=PUT run=DRY_RUN expiry=2026-10-13 spot_paise=2501240 "
                            "otm_bp=200 strike_paise=2450000 qty=65 ltp_paise=1500 buy_limit_paise=1550 "
                            "product=NRML product_in_orders=YES") &&
              contains(all, "dry_run=COMPLETE orders=NONE quoted=YES"),
          "dry run: 2% OTM put, 65 qty, BUY at LTP + 0.50, NRML; nothing sent");
}

void test_kill_switch_exit(const std::string& side)
{
    g_side = side;
    const std::uint64_t ins = side == "--side=CALL" ? ins_probe_ce : ins_probe_pe;
    FakeEnvironment env;
    add_probe_strikes(env);
    env.start_minute = 14 * 60;
    env.config.set("LT_KILL_SWITCH_FILE", "syn/kill.json");
    const int code = run_hooked(env, [](FakeEnvironment& e) {
        if (e.venue.orders.size() >= 1 && e.files.count("syn/kill.json") == 0) {
            e.files["syn/kill.json"] = R"({"date":"2026-10-07","reason":"MANUAL"})";
        }
    });
    const std::string all = env.all_output();
    check(code == condor_exit_pass && env.venue.orders.size() == 2 && env.venue.orders[0].buy &&
              env.venue.orders[0].qty == 65 && !env.venue.orders[1].buy && env.venue.net(ins) == 0 &&
              contains(all, "probe event=KILL_SWITCH") && !contains(all, "event=TIME_EXIT") &&
              read_condor_state_phase(env.state()) == std::string{"FLAT"},
          side + " probe: BUY 65, then the kill switch sells it; flat, state FLAT");
    check_no_secrets(env, side + " probe");
}

void test_other_exits()
{
    {
        g_side = "--side=CALL";
        FakeEnvironment env;
        add_probe_strikes(env);
        env.start_minute = 14 * 60;
        env.exit_after_orders = 1;
        const int code = run_cli(env, live_args());
        check(code == condor_exit_pass && contains(env.all_output(), "probe event=OPERATOR_EXIT") &&
                  env.venue.net(ins_probe_ce) == 0,
              "probe: x sells and ends flat");
    }
    {
        g_side = "--side=CALL";
        FakeEnvironment env;
        add_probe_strikes(env);
        const int code = run_cli(env, live_args());
        check(code == condor_exit_pass && contains(env.all_output(), "probe event=TIME_EXIT") &&
                  env.venue.net(ins_probe_ce) == 0,
              "probe: time exit sells");
    }
    {
        g_side = "--side=PUT";
        FakeEnvironment env;
        add_probe_strikes(env);
        env.venue.never_fill.insert(ins_probe_pe);
        const int code = run_cli(env, live_args());
        check(code == condor_exit_failed && env.venue.orders.size() == 1 &&
                  env.venue.orders[0].state == "S_CXL" &&
                  read_condor_state_phase(env.state()) == std::string{"FLAT"},
              "probe: BUY not filled -> cancelled, nothing held, exit 1");
    }
    {
        g_side = "--side=CALL";
        FakeEnvironment env;
        add_probe_strikes(env);
        env.config.set("LT_STRATEGY_PLACE_STATIC_STRINGS", "seg:SEGA,productType:MIS");
        check(run_cli(env, live_args()) == condor_exit_setup_failed && env.credential_reads == 0 &&
                  contains(env.all_output(), "PRODUCT_TYPE_NOT_IN_ORDERS"),
              "probe: refuses orders without productType:NRML");
    }
    {
        g_side = "--side=CALL";
        FakeEnvironment env;
        add_probe_strikes(env);
        env.config.set("LT_KILL_SWITCH_FILE", "syn/kill.json");
        env.files["syn/kill.json"] = R"({"date":"2026-10-07","reason":"MANUAL"})";
        check(run_cli(env, live_args()) == condor_exit_refused && env.credential_reads == 0,
              "probe: no entry while the kill switch is active");
    }
}

}  // namespace

int main()
{
    test_strike_and_arguments();
    test_dry_run();
    test_kill_switch_exit("--side=CALL");
    test_kill_switch_exit("--side=PUT");
    test_other_exits();
    return lt_test::finish("test_long_probe");
}
