// Strategy 2 (DOWN) / Strategy 3 (UP) trending iron fly at its offline
// boundaries: leg sizes per mode, mark-to-market, arguments, dry-run plan,
// full runs against an in-memory venue on a fake clock (RMS entry order,
// per-side stop, profit target, time exit, unwind, uncertain orders), and
// refusals. Fixtures follow test_iron_condor.cpp.
// No socket is opened. Hosts are RFC 2606 reserved names; every credential,
// name, id, and value is synthetic.

#include "test_support.hpp"

#include <live_transport/trending_fly.hpp>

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
    source.set("LT_STRATEGY_PLACE_STATIC_STRINGS", "seg:SEGA,prd:PRDA");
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
    bool stuck{false};  // Part-filled; fills no further.
};

// A venue that fills a limit order in full at the instrument's price when the
// limit crosses it (BUY: limit >= price; SELL: limit <= price), at the next
// book read. Instruments in `never_fill` stay open. LIVE-TR-017 switches: an
// unknown placement may still be recorded (`unknown_place_records`); book reads
// may fail (`fail_book_count` reads once `fail_book_when_orders` orders exist,
// or every read after an unknown placement with `book_down_on_unknown`); an
// instrument in `partial_fill` fills only that many on its next crossing and
// then stays open.
class FakeVenue final : public HttpTransportPort {
  public:
    explicit FakeVenue(FakeClock& clock) : clock_{clock} {}

    HttpResult send(const HttpRequest& request) noexcept override
    {
        try {
            requests.push_back(request);
            clock_.advance(milliseconds{25});
            if (request.operation == "trend_session") {
                return HttpResponse{session_status, {}, std::string{session_ok}};
            }
            if (request.operation == "trend_place") {
                return place(request);
            }
            if (request.operation == "trend_cancel") {
                const std::size_t at = request.target.find("oid=");
                const std::uint64_t oid = std::stoull(request.target.substr(at + 4));
                for (VenueOrder& o : orders) {
                    if (o.oid == oid && o.state == "S_OPEN") {
                        o.state = "S_CXL";
                    }
                }
                return HttpResponse{200, {}, "{}"};
            }
            if (request.operation == "trend_book") {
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
            if (unknown_place_records) {
                o.oid = next_oid++;
                orders.push_back(o);
            }
            if (book_down_on_unknown) {
                book_down = true;
            }
            return TransportFailure::OUTCOME_UNKNOWN;
        }
        o.oid = next_oid++;
        orders.push_back(o);
        return HttpResponse{200, {}, R"({"result":{"oid":)" + std::to_string(o.oid) + "}}"};
    }

    HttpResult book()
    {
        ++book_reads;
        if (book_down) {
            ++failed_book_reads;
            return TransportFailure::OUTCOME_UNKNOWN;
        }
        if (fail_book_count > 0 && orders.size() >= fail_book_when_orders) {
            --fail_book_count;
            ++failed_book_reads;
            return TransportFailure::OUTCOME_UNKNOWN;
        }
        std::string body = R"({"result":[{"tg":"OTHER1","oid":1,"st":"S_OPEN","fq":0,"ap":"0"})";
        for (VenueOrder& o : orders) {
            if (o.state == "S_OPEN" && never_fill.count(o.ins) == 0 && !o.stuck) {
                const std::uint64_t p = price.at(o.ins);
                if ((o.buy && o.limit >= p) || (!o.buy && o.limit <= p)) {
                    const auto part = partial_fill.find(o.ins);
                    if (part != partial_fill.end() && part->second < o.qty) {
                        o.filled = part->second;
                        o.stuck = true;
                        partial_fill.erase(part);
                    } else {
                        o.state = "S_FILL";
                        o.filled = o.qty;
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
    bool unknown_place_records{false};
    bool book_down_on_unknown{false};
    bool book_down{false};
    std::size_t fail_book_when_orders{0};
    std::uint32_t fail_book_count{0};
    std::uint32_t book_reads{0};
    std::uint32_t failed_book_reads{0};
    std::map<std::uint64_t, std::uint64_t> partial_fill;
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

class FakeEnvironment final : public CondorEnvironment {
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
            if (path == "syn/ltp_backup.json" && backup_live) {
                return snapshot_at(base_utc_ns +
                                   static_cast<std::uint64_t>(fake_clock.elapsed().count()) * 1000000ULL);
            }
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
        return snapshot_at(frozen_at_ns.value_or(
            base_utc_ns + static_cast<std::uint64_t>(fake_clock.elapsed().count()) * 1000000ULL));
    }

    [[nodiscard]] std::string snapshot_at(std::uint64_t written) const
    {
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
    bool backup_live{false};
    std::size_t exit_after_orders{0};
    std::uint32_t start_minute{14 * 60 + 55};
    std::vector<std::string> out_lines;
    std::vector<std::string> err_lines;
    int credential_reads{0};
    int transports{0};
    int state_writes{0};
};

std::vector<std::string> common_args()
{
    return {"--tick-size=0.05",          "--dhan-master=syn/dhan.csv",
            "--xts-master=syn/xts.csv",  "--spot-file=syn/health.json",
            "--ltp-file=syn/ltp.json",   "--state-file=syn/state.json"};
}

std::string g_mode = "--mode=DOWN";

std::vector<std::string> live_args()
{
    std::vector<std::string> a = common_args();
    a.push_back(g_mode);
    for (const std::string& s :
         {std::string{"--execute-trend"}, std::string{"--auth-id=GATE-SYN-089"},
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
    return run_trend_cli(views, env);
}

// Runs `hook` before every file read, so a test can move prices or freeze
// the snapshot once the entry exists.
class HookedEnvironment final : public CondorEnvironment {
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
    return run_trend_cli(views, hooked);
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

// ---------------------------------------------------------------------------
// Pure functions and arguments
// ---------------------------------------------------------------------------

constexpr std::size_t i_hce = static_cast<std::size_t>(CondorLegRole::HEDGE_CE);
constexpr std::size_t i_hpe = static_cast<std::size_t>(CondorLegRole::HEDGE_PE);
constexpr std::size_t i_sce = static_cast<std::size_t>(CondorLegRole::SHORT_CE);
constexpr std::size_t i_spe = static_cast<std::size_t>(CondorLegRole::SHORT_PE);

std::uint64_t qty_of(std::uint64_t ins, const std::array<std::uint64_t, condor_leg_count>& q)
{
    return ins == ins_hedge_ce   ? q[i_hce]
           : ins == ins_hedge_pe ? q[i_hpe]
           : ins == ins_short_ce ? q[i_sce]
                                 : q[i_spe];
}

void test_strategy11_options();

void test_quantities()
{
    const auto down = trend_leg_quantities(TrendMode::DOWN);
    const auto up = trend_leg_quantities(TrendMode::UP);
    check(down[i_sce] == 130 && down[i_hce] == 130 && down[i_spe] == 65 && down[i_hpe] == 65,
          "quantities: DOWN = CE side 2 lots (130), PE side 1 lot (65)");
    check(up[i_spe] == 130 && up[i_hpe] == 130 && up[i_sce] == 65 && up[i_hce] == 65,
          "quantities: UP = PE side 2 lots (130), CE side 1 lot (65)");
}

void test_mark_to_market()
{
    std::array<CondorLeg, condor_leg_count> legs{};
    const CondorLegRole roles[] = {CondorLegRole::HEDGE_CE, CondorLegRole::HEDGE_PE,
                                   CondorLegRole::SHORT_CE, CondorLegRole::SHORT_PE};
    const std::uint64_t qty[] = {260, 130, 260, 130};
    const std::uint64_t entry[] = {150, 160, 10000, 9000};
    for (std::size_t i = 0; i < 4; ++i) {
        legs[i].role = roles[i];
        legs[i].open_qty = qty[i];
        legs[i].entry_paise = entry[i];
    }
    std::array<std::optional<std::uint64_t>, condor_leg_count> ltps{};
    ltps[i_sce] = 6000;
    ltps[i_spe] = 9000;
    // Shorts: (100 - 60) x 260 = +10,400.00; hedges unquoted at 0: -(1.50 x 260 + 1.60 x 130).
    check(trend_mark_to_market(legs, ltps, 0) == std::int64_t{1040000 - 39000 - 20800},
          "mtm: shorts at LTP, unquoted hedges at 0");
    ltps[i_hce] = 100;
    check(trend_mark_to_market(legs, ltps, 5000) == std::int64_t{5000 + 1040000 - 13000 - 20800},
          "mtm: quoted hedge at its LTP, plus realised");
    ltps[i_spe].reset();
    check(!trend_mark_to_market(legs, ltps, 0), "mtm: none while an open short has no LTP");
    legs[i_spe].open_qty = 0;
    check(trend_mark_to_market(legs, ltps, 0).has_value(), "mtm: a closed short needs no LTP");
}

std::variant<TrendOptions, DrillArgFailure> parse(std::vector<std::string> a)
{
    const std::vector<std::string_view> v{a.begin(), a.end()};
    return parse_trend_arguments(v);
}

void test_arguments()
{
    {
        std::vector<std::string> a = common_args();
        a.emplace_back("--dry-run");
        const auto r = parse(a);
        check(std::holds_alternative<DrillArgFailure>(r) &&
                  std::get<DrillArgFailure>(r).kind == DrillArgError::INCOMPLETE &&
                  std::get<DrillArgFailure>(r).flag == flag_mode,
              "args: --mode is required");
    }
    {
        std::vector<std::string> a = common_args();
        a.emplace_back("--dry-run");
        a.emplace_back("--mode=SIDEWAYS");
        const auto r = parse(a);
        check(std::holds_alternative<DrillArgFailure>(r) &&
                  std::get<DrillArgFailure>(r).kind == DrillArgError::INVALID_VALUE,
              "args: an unknown mode is refused");
    }
    {
        std::vector<std::string> a = live_args();
        std::replace(a.begin(), a.end(), std::string{"--execute-trend"},
                     std::string{"--execute-condor"});
        check(std::holds_alternative<DrillArgFailure>(parse(a)),
              "args: Strategy 1's --execute-condor does not arm this binary");
    }
    {
        std::vector<std::string> a = live_args();
        a.erase(std::find(a.begin(), a.end(), "--execute-trend"));
        const auto r = parse(a);
        check(std::holds_alternative<TrendOptions>(r) && !std::get<TrendOptions>(r).base.execute,
              "args: without --execute-trend the run is not armed");
    }
    {
        std::vector<std::string> a = live_args();
        a.emplace_back("--profit-target=12500.50");
        const auto r = parse(a);
        check(std::holds_alternative<TrendOptions>(r) &&
                  std::get<TrendOptions>(r).profit_target_paise == 1250050 &&
                  std::get<TrendOptions>(r).base.execute &&
                  *std::get<TrendOptions>(r).mode == TrendMode::DOWN,
              "args: profit target in rupees; mode and execute parsed");
    }
    {
        const auto r = parse(live_args());
        check(std::holds_alternative<TrendOptions>(r) &&
                  std::get<TrendOptions>(r).profit_target_paise == 400000,
              "args: default profit target Rs 4,000");
    }
    {
        std::vector<std::string> a = live_args();
        a.emplace_back("--profit-target=0");
        const auto r = parse(a);
        check(std::holds_alternative<TrendOptions>(r) &&
                  std::get<TrendOptions>(r).profit_target_paise == 0,
              "args: --profit-target=0 accepted (no target, LIVE-TR-017)");
    }
    for (const std::string bad :
         {std::string{"--profit-target=abc"}, std::string{"--profit-target=100000.01"},
          std::string{"--profit-target=-1"}}) {
        std::vector<std::string> a = live_args();
        a.push_back(bad);
        check(std::holds_alternative<DrillArgFailure>(parse(a)), "args: bad profit target refused");
    }
}

// ---------------------------------------------------------------------------
// Runs
// ---------------------------------------------------------------------------

void test_dry_run(const std::string& mode)
{
    g_mode = mode;
    FakeEnvironment env;
    std::vector<std::string> a = common_args();
    a.emplace_back("--dry-run");
    a.push_back(mode);
    const int code = run_cli(env, a);
    const std::string all = env.all_output();
    const bool down = mode == "--mode=DOWN";
    check(code == condor_exit_pass && env.credential_reads == 0 && env.transports == 0 &&
              env.venue.requests.empty() && env.state().empty(),
          mode + " dry run: exit 0, no credential, transport, request, or state");
    check(contains(all, down ? "strategy=2_TRENDING_DOWN trend=DOWN run=DRY_RUN"
                             : "strategy=3_TRENDING_UP trend=UP run=DRY_RUN") &&
              contains(all, "profit_target_paise=400000"),
          mode + " dry run: strategy and target printed");
    check(contains(all, std::string{"leg=HEDGE_CE strike_paise=2600000 qty="} +
                            (down ? "130 lots=2" : "65 lots=1")) &&
              contains(all, std::string{"leg=SHORT_CE strike_paise=2500000 qty="} +
                                (down ? "130 lots=2" : "65 lots=1")) &&
              contains(all, std::string{"leg=HEDGE_PE strike_paise=2400000 qty="} +
                                (down ? "65 lots=1" : "130 lots=2")) &&
              contains(all, std::string{"leg=SHORT_PE strike_paise=2500000 qty="} +
                                (down ? "65 lots=1" : "130 lots=2")),
          mode + " dry run: strikes and quantities per leg");
    check(contains(all, "dry_run=COMPLETE orders=NONE shorts_quoted=YES snapshot_fresh=YES"),
          mode + " dry run: complete");
    check_no_secrets(env, mode + " dry run");
}

void test_pass_time_exit(const std::string& mode)
{
    g_mode = mode;
    const auto q = trend_leg_quantities(mode == "--mode=DOWN" ? TrendMode::DOWN : TrendMode::UP);
    FakeEnvironment env;
    const int code = run_cli(env, live_args());
    const auto seq = order_sequence(env.venue);
    const std::vector<std::pair<std::uint64_t, bool>> expected{
        {ins_hedge_ce, true},  {ins_hedge_pe, true},  {ins_short_ce, false},
        {ins_short_pe, false}, {ins_short_ce, true},  {ins_hedge_ce, false},
        {ins_short_pe, true},  {ins_hedge_pe, false}};
    check(code == condor_exit_pass, mode + " pass: exit 0 after the time exit");
    check(seq == expected, mode + " pass: hedges BUY first, then shorts; short closed before hedge");
    bool sizes = true;
    for (const VenueOrder& o : env.venue.orders) {
        sizes = sizes && o.qty == qty_of(o.ins, q) && o.filled == o.qty;
    }
    check(sizes, mode + " pass: every order at its leg's quantity and fully filled");
    check(env.venue.net(ins_short_ce) == 0 && env.venue.net(ins_short_pe) == 0 &&
              env.venue.net(ins_hedge_ce) == 0 && env.venue.net(ins_hedge_pe) == 0,
          mode + " pass: flat on every leg");
    check(read_condor_state_phase(env.state()) == std::string{"FLAT"},
          mode + " pass: state file ends FLAT");
    const std::string all = env.all_output();
    check(contains(all, "event=TIME_EXIT") && contains(all, "summary outcome=PASS") &&
              !contains(all, "event=PROFIT_TARGET") && !contains(all, "event=STOP_LOSS"),
          mode + " pass: time exit, no stop, no target");
    check_no_secrets(env, mode + " pass");
}

void test_stop_loss_one_side()
{
    g_mode = "--mode=DOWN";
    FakeEnvironment env;
    env.start_minute = 14 * 60;
    const int code = run_hooked(env, [](FakeEnvironment& e) {
        if (e.venue.orders.size() >= 4) {
            e.ltps[601] = 20000;
            e.venue.price[ins_short_ce] = 20000;
        }
    });
    const std::string all = env.all_output();
    check(code == condor_exit_pass, "stop: run ends flat, exit 0");
    check(contains(all, "event=STOP_LOSS leg=SHORT_CE ltp_paise=20000 stop_paise=20000") &&
              !contains(all, "event=STOP_LOSS leg=SHORT_PE"),
          "stop: CE stop at fill x 2.0; PE untouched");
    check(env.venue.orders.size() == 8 && env.venue.orders[4].ins == ins_short_ce &&
              env.venue.orders[4].buy && env.venue.orders[4].qty == 130 &&
              env.venue.orders[4].limit == 20300 && env.venue.orders[5].ins == ins_hedge_ce &&
              !env.venue.orders[5].buy && env.venue.orders[5].qty == 130 &&
              env.venue.orders[6].ins == ins_short_pe && env.venue.orders[6].qty == 65,
          "stop: CE short (130) bought back at min(LTP + 3, fill x 2.2), then its hedge; PE later");
    check(contains(all, "event=TIME_EXIT"), "stop: PE side closed at the time exit");
}

void test_profit_target()
{
    g_mode = "--mode=DOWN";
    FakeEnvironment env;
    env.start_minute = 14 * 60;
    // CE short falls from 100.00 to 60.00: +40 x 130 = +5,200 less unquoted
    // hedges at 0 (-299) = +4,901 >= 4,000.
    const int code = run_hooked(env, [](FakeEnvironment& e) {
        if (e.venue.orders.size() >= 4) {
            e.ltps[601] = 6000;
            e.venue.price[ins_short_ce] = 6000;
        }
    });
    const std::string all = env.all_output();
    check(code == condor_exit_pass && contains(all, "event=PROFIT_TARGET mtm_paise=490100") &&
              !contains(all, "event=TIME_EXIT"),
          "target: every side squared off when MTM reaches Rs 4,000");
    check(env.venue.net(ins_short_ce) == 0 && env.venue.net(ins_short_pe) == 0 &&
              env.venue.net(ins_hedge_ce) == 0 && env.venue.net(ins_hedge_pe) == 0 &&
              read_condor_state_phase(env.state()) == std::string{"FLAT"},
          "target: flat, state FLAT");
    // Realised: CE +40 x 130; PE 0; the venue fills the hedge sales at their
    // entry prices (1.50, 1.60), so the hedges add 0.
    check(contains(all, "summary outcome=PASS realised_paise=520000"),
          "target: realised P&L reported");
}

void test_target_not_reached_below()
{
    g_mode = "--mode=UP";
    FakeEnvironment env;
    env.start_minute = 14 * 60;
    // PE short (130 in UP) falls 30.00: +3,900 less hedges (-1.50 x 65 - 1.60 x 130)
    // = +3,594.50 < 4,000: no target exit.
    const int code = run_hooked(env, [](FakeEnvironment& e) {
        if (e.venue.orders.size() >= 4) {
            e.ltps[602] = 6000;
            e.venue.price[ins_short_pe] = 6000;
        }
    });
    const std::string all = env.all_output();
    check(code == condor_exit_pass && !contains(all, "event=PROFIT_TARGET") &&
              contains(all, "event=TIME_EXIT"),
          "target: below Rs 4,000 the run holds to the time exit");
}

void test_hedge_not_filled()
{
    g_mode = "--mode=UP";
    FakeEnvironment env;
    env.venue.never_fill.insert(ins_hedge_pe);
    const int code = run_cli(env, live_args());
    check(code == condor_exit_manual_action && env.venue.orders.size() == 3 &&
              env.venue.orders[1].state == "S_CXL" && env.venue.orders[1].qty == 130 &&
              env.venue.orders[2].ins == ins_hedge_ce && !env.venue.orders[2].buy &&
              env.venue.orders[2].qty == 65,
          "hedge unfilled: PE hedge (130) cancelled; CE hedge (65) sold; no short placed");
    check(env.venue.net(ins_hedge_ce) == 0 && env.venue.net(ins_hedge_pe) == 0 &&
              read_condor_state_phase(env.state()) == std::string{"MANUAL"},
          "hedge unfilled: flat; state MANUAL blocks a restart");
}

void test_short_not_filled()
{
    g_mode = "--mode=DOWN";
    FakeEnvironment env;
    env.venue.never_fill.insert(ins_short_pe);
    const int code = run_cli(env, live_args());
    check(code == condor_exit_manual_action && env.venue.net(ins_short_ce) == 0 &&
              env.venue.net(ins_short_pe) == 0 && env.venue.net(ins_hedge_ce) == 0 &&
              env.venue.net(ins_hedge_pe) == 0,
          "short unfilled: everything unwound");
}

// ---------------------------------------------------------------------------
// LIVE-TR-017
// ---------------------------------------------------------------------------

bool all_flat(const FakeEnvironment& env)
{
    return env.venue.net(ins_short_ce) == 0 && env.venue.net(ins_short_pe) == 0 &&
           env.venue.net(ins_hedge_ce) == 0 && env.venue.net(ins_hedge_pe) == 0;
}

std::size_t count_orders(const FakeVenue& v, std::uint64_t ins, bool buy)
{
    std::size_t n = 0;
    for (const VenueOrder& o : v.orders) {
        n += o.ins == ins && o.buy == buy ? 1 : 0;
    }
    return n;
}

int run_hooked_with(FakeEnvironment& env, const std::vector<std::string>& extra,
                    std::function<void(FakeEnvironment&)> hook)
{
    HookedEnvironment hooked{env, std::move(hook)};
    std::vector<std::string> args = live_args();
    args.insert(args.end(), extra.begin(), extra.end());
    const std::vector<std::string_view> views{args.begin(), args.end()};
    return run_trend_cli(views, hooked);
}

void test_tr017_trend_arguments()
{
    g_mode = "--mode=DOWN";
    {
        const auto r = parse(live_args());
        const auto* o = std::get_if<TrendOptions>(&r);
        check(o && o->side_stop_mult == 200 && !o->atm_strike_paise &&
                  o->base.short_reprice_tries == 3 && o->base.short_max_slip_paise == 300,
              "tr017 args: defaults side stop x2.0, no ATM override, 3 re-prices, Rs 3.00 slip");
    }
    const std::pair<std::string, std::uint64_t> mults[] = {
        {"--side-stop-mult=0", 0}, {"--side-stop-mult=1.1", 110}, {"--side-stop-mult=5", 500},
        {"--side-stop-mult=2.25", 225}, {"--side-stop-mult=0.0", 0}};
    for (const auto& [arg, want] : mults) {
        std::vector<std::string> a = live_args();
        a.push_back(arg);
        const auto r = parse(a);
        check(std::holds_alternative<TrendOptions>(r) &&
                  std::get<TrendOptions>(r).side_stop_mult == want,
              "tr017 args: accepted " + arg);
    }
    {
        std::vector<std::string> a = live_args();
        a.emplace_back("--atm-strike=25050");
        a.emplace_back("--short-reprice-tries=5");
        a.emplace_back("--short-max-slip=0");
        const auto r = parse(a);
        const auto* o = std::get_if<TrendOptions>(&r);
        check(o && o->atm_strike_paise == std::uint64_t{2505000} &&
                  o->base.short_reprice_tries == 5 && o->base.short_max_slip_paise == 0,
              "tr017 args: --atm-strike=25050, re-price options forwarded to the shared parser");
    }
    const std::pair<std::string, std::string_view> bad[] = {
        {"--side-stop-mult=1.0", flag_side_stop_mult},  {"--side-stop-mult=1.09", flag_side_stop_mult},
        {"--side-stop-mult=5.01", flag_side_stop_mult}, {"--side-stop-mult=x", flag_side_stop_mult},
        {"--side-stop-mult=", flag_side_stop_mult},     {"--side-stop-mult", flag_side_stop_mult},
        {"--atm-strike=25025", flag_atm_strike},        {"--atm-strike=0", flag_atm_strike},
        {"--atm-strike=abc", flag_atm_strike},          {"--atm-strike=", flag_atm_strike},
        {"--atm-strike=-25000", flag_atm_strike},       {"--short-reprice-tries=9", flag_short_reprice_tries},
    };
    for (const auto& [arg, flag] : bad) {
        std::vector<std::string> a = live_args();
        a.push_back(arg);
        const auto r = parse(a);
        const auto* f = std::get_if<DrillArgFailure>(&r);
        check(f && f->kind == DrillArgError::INVALID_VALUE && f->flag == flag,
              "tr017 args: refused " + arg);
    }
    bool same = true;
    for (std::uint64_t fill = 1; fill <= 30000; fill += 7) {
        same = same && trend_stop_paise(fill, 200) == condor_stop_paise(fill);
    }
    check(same && trend_stop_paise(10000, 150) == 15000 && trend_stop_paise(12345, 110) == 13580 &&
              trend_stop_paise(10000, 0) == 0,
          "tr017: side stop = fill x mult (x2.0 identical to the iron fly rule); 0 = none");
}

// (i) Uncertain send, the order is in the book: the run continues.
void test_trend_uncertain_found()
{
    g_mode = "--mode=DOWN";
    FakeEnvironment env;
    env.venue.unknown_place_for = ins_short_ce;
    env.venue.unknown_place_records = true;
    const int code = run_cli(env, live_args());
    const std::string all = env.all_output();
    check(code == condor_exit_pass && env.venue.orders.size() == 8 && all_flat(env) &&
              contains(all, "trend event=UNCERTAIN_RESOLVED result=FOUND leg=SHORT_CE side=SELL "
                            "state=FILLED filled=130") &&
              !contains(all, "MANUAL_ACTION_REQUIRED"),
          "trend uncertain found: resolved FOUND, run continues, flat, exit 0");
}

// (ii) Uncertain send, absent after the resolve window: re-placed.
void test_trend_uncertain_absent()
{
    g_mode = "--mode=DOWN";
    FakeEnvironment env;
    env.venue.unknown_place_for = ins_short_ce;
    const int code = run_cli(env, live_args());
    const std::string all = env.all_output();
    check(code == condor_exit_pass && env.venue.orders.size() == 8 && all_flat(env) &&
              contains(all, "trend event=UNCERTAIN_RESOLVED result=ABSENT leg=SHORT_CE") &&
              contains(all, "trend event=REPRICE leg=SHORT_CE attempt=1 qty=130 limit_paise=9900") &&
              env.venue.orders[3].ins == ins_short_ce && env.venue.orders[3].qty == 130 &&
              env.venue.orders[3].state == "S_FILL",
          "trend uncertain absent: not placed, re-placed with a new tag, run continues, exit 0");
}

// (iii) Uncertain send, book unreadable: MANUAL as before.
void test_trend_uncertain_unreadable()
{
    g_mode = "--mode=DOWN";
    FakeEnvironment env;
    env.venue.unknown_place_for = ins_short_ce;
    env.venue.book_down_on_unknown = true;
    const int code = run_cli(env, live_args());
    const std::string all = env.all_output();
    check(code == condor_exit_manual_action && env.venue.orders.size() == 3 &&
              read_condor_state_phase(env.state()) == std::string{"MANUAL"} &&
              contains(all, "trend event=UNCERTAIN_RESOLVED result=UNREADABLE leg=SHORT_CE") &&
              contains(all, "step=SHORTS result=FAIL error=ORDER_UNCERTAIN") &&
              contains(all, "MANUAL_ACTION_REQUIRED"),
          "trend uncertain unreadable: MANUAL, nothing more sent");
}

// (iv) One failed book read mid-window: no effect.
void test_trend_book_read_fails_once()
{
    g_mode = "--mode=DOWN";
    FakeEnvironment env;
    env.venue.fail_book_when_orders = 4;
    env.venue.fail_book_count = 1;
    const int code = run_cli(env, live_args());
    const std::string all = env.all_output();
    check(code == condor_exit_pass && env.venue.orders.size() == 8 && all_flat(env) &&
              env.venue.failed_book_reads == 1 && contains(all, "trend event=BOOK_READ result=FAIL") &&
              !contains(all, "certain=NO") && !contains(all, "event=CANCEL") &&
              !contains(all, "event=REPRICE"),
          "trend book read fails once: logged, no effect, exit 0");
}

// (v) Short re-priced and filled on the 2nd try.
void test_trend_reprice_second_try()
{
    g_mode = "--mode=DOWN";
    FakeEnvironment env;
    env.venue.price[ins_short_ce] = 9850;
    const int code = run_hooked(env, [](FakeEnvironment& e) {
        if (e.venue.orders.size() >= 4) {
            e.ltps[601] = 9850;
        }
    });
    const std::string all = env.all_output();
    check(code == condor_exit_pass && all_flat(env) && env.venue.orders.size() == 9 &&
              env.venue.orders[2].state == "S_CXL" && env.venue.orders[4].ins == ins_short_ce &&
              env.venue.orders[4].limit == 9750 && env.venue.orders[4].qty == 130 &&
              env.venue.orders[4].state == "S_FILL" &&
              contains(all, "trend event=REPRICE leg=SHORT_CE attempt=1 qty=130 limit_paise=9750 "
                            "first_limit_paise=9900") &&
              contains(all, "leg=SHORT_CE qty=130 entry_paise=9850 stop_paise=19700"),
          "trend re-price: cancelled, re-placed at 97.50, filled; entry and stop from the fill");
}

// (vi) Re-price beyond the max slip: unwind as before.
void test_trend_reprice_beyond_slip()
{
    g_mode = "--mode=DOWN";
    FakeEnvironment env;
    env.venue.price[ins_short_ce] = 9000;
    const int code = run_hooked(env, [](FakeEnvironment& e) {
        if (e.venue.orders.size() >= 4) {
            e.ltps[601] = 9000;
        }
    });
    const std::string all = env.all_output();
    check(code == condor_exit_manual_action && all_flat(env) &&
              count_orders(env.venue, ins_short_ce, false) == 1 &&
              contains(all, "trend event=REPRICE leg=SHORT_CE attempt=1 qty=130 limit_paise=8900 "
                            "first_limit_paise=9900 result=STOP error=BEYOND_MAX_SLIP") &&
              contains(all, "step=SHORTS result=FAIL error=NOT_FILLED"),
          "trend re-price beyond slip: no second SELL, unwound, exit 4");
}

// (vii) Partial fill, then the remainder re-priced.
void test_trend_reprice_partial()
{
    g_mode = "--mode=DOWN";
    FakeEnvironment env;
    env.venue.partial_fill[ins_short_ce] = 65;
    const int code = run_hooked(env, [](FakeEnvironment& e) {
        if (e.venue.orders.size() >= 4) {
            e.ltps[601] = 9800;
            e.venue.price[ins_short_ce] = 9800;
        }
    });
    const std::string all = env.all_output();
    bool buyback = false;
    for (const VenueOrder& o : env.venue.orders) {
        buyback = buyback || (o.ins == ins_short_ce && o.buy && o.qty == 130 && o.filled == 130);
    }
    // (65 x 100.00 + 65 x 98.00) / 130 = 99.00; stop 198.00.
    check(code == condor_exit_pass && all_flat(env) && env.venue.orders[2].filled == 65 &&
              env.venue.orders[2].state == "S_CXL" && env.venue.orders[4].qty == 65 &&
              env.venue.orders[4].limit == 9700 && env.venue.orders[4].filled == 65 &&
              contains(all, "leg=SHORT_CE qty=130 entry_paise=9900 stop_paise=19800") && buyback,
          "trend partial: 65 + 65 re-priced; weighted entry 99.00; exit buys back 130");
    // P&L: realised CE = (99.00 - 98.00 buy-back fill) x 130 = +130.00.
    check(contains(all, "summary outcome=PASS realised_paise=13000"),
          "trend partial: realised P&L from the weighted entry");
}

void test_trend_run_kill_file()
{
    g_mode = "--mode=DOWN";
    {
        FakeEnvironment env;
        env.files["syn/run_kill.json"] = R"({"date":"2026-10-07","reason":"V5_STOP"})";
        std::vector<std::string> a = live_args();
        a.emplace_back("--LT_RUN_KILL_FILE=syn/run_kill.json");
        check(run_cli(env, a) == condor_exit_refused && env.credential_reads == 0 &&
                  env.venue.requests.empty() && contains(env.all_output(), "RUN_KILL_ACTIVE"),
              "run kill: active today at start -> refused, no credential, no request");
    }
    {
        FakeEnvironment env;
        env.files["syn/run_kill.json"] = R"({"date":"2026-10-06","reason":"V5_STOP"})";
        env.venue.never_fill = {ins_hedge_ce, ins_hedge_pe};
        std::vector<std::string> a = live_args();
        a.emplace_back("--LT_RUN_KILL_FILE=syn/run_kill.json");
        check(run_cli(env, a) == condor_exit_failed,
              "run kill: yesterday's file does not block today");
    }
    {
        FakeEnvironment env;
        env.start_minute = 14 * 60;
        env.config.set("LT_KILL_SWITCH_FILE", "syn/kill.json");
        const int code = run_hooked_with(
            env, {"--LT_RUN_KILL_FILE=syn/run_kill.json"}, [](FakeEnvironment& e) {
                if (e.venue.orders.size() >= 4 && e.files.count("syn/run_kill.json") == 0) {
                    e.files["syn/run_kill.json"] = R"({"date":"2026-10-07","reason":"V5_STOP"})";
                }
            });
        const std::string all = env.all_output();
        check(code == condor_exit_pass && contains(all, "trend event=RUN_KILL") &&
                  !contains(all, "event=KILL_SWITCH") && !contains(all, "event=TIME_EXIT") &&
                  all_flat(env) && read_condor_state_phase(env.state()) == std::string{"FLAT"},
              "run kill: trips mid-run -> every leg squared off (RUN_KILL), flat, exit 0");
    }
    {
        FakeEnvironment env;
        std::vector<std::string> a = live_args();
        a.emplace_back(std::string{"--LT_RUN_KILL_FILE=bad"} + '\x01' + "path");
        check(run_cli(env, a) == condor_exit_setup_failed && env.venue.requests.empty() &&
                  contains(env.all_output(), "key=LT_RUN_KILL_FILE"),
              "run kill: an invalid path is refused before any request");
    }
}

void test_trend_profit_target_zero()
{
    g_mode = "--mode=DOWN";
    FakeEnvironment env;
    env.start_minute = 14 * 60;
    const int code = run_hooked_with(env, {"--profit-target=0"}, [](FakeEnvironment& e) {
        if (e.venue.orders.size() >= 4) {
            e.ltps[601] = 6000;  // MTM +4,901 would pass the default Rs 4,000 target.
            e.venue.price[ins_short_ce] = 6000;
        }
    });
    const std::string all = env.all_output();
    check(code == condor_exit_pass && !contains(all, "event=PROFIT_TARGET") &&
              contains(all, "event=TIME_EXIT") && contains(all, "profit_target_paise=NONE") &&
              all_flat(env),
          "profit target 0: no target exit; holds to the time exit");
}

void test_trend_side_stop_mult()
{
    g_mode = "--mode=DOWN";
    {
        FakeEnvironment env;
        env.start_minute = 14 * 60;
        const int code = run_hooked_with(env, {"--side-stop-mult=0"}, [](FakeEnvironment& e) {
            if (e.venue.orders.size() >= 4) {
                e.ltps[601] = 40000;  // 4x the fill: far beyond any stop.
                e.venue.price[ins_short_ce] = 40000;
            }
        });
        const std::string all = env.all_output();
        check(code == condor_exit_pass && !contains(all, "event=STOP_LOSS") &&
                  contains(all, "event=TIME_EXIT") && all_flat(env) &&
                  contains(all, "side_stop_mult_x100=NONE") &&
                  contains(all, "leg=SHORT_CE qty=130 entry_paise=10000 stop_paise=0"),
              "side stop 0: never stops; held to the time exit");
    }
    {
        FakeEnvironment env;
        env.start_minute = 14 * 60;
        const int code = run_hooked_with(env, {"--side-stop-mult=2.5"}, [](FakeEnvironment& e) {
            if (e.venue.orders.size() >= 4) {
                e.ltps[601] = 25000;
                e.venue.price[ins_short_ce] = 25000;
            }
        });
        const std::string all = env.all_output();
        check(code == condor_exit_pass &&
                  contains(all, "event=STOP_LOSS leg=SHORT_CE ltp_paise=25000 stop_paise=25000") &&
                  !contains(all, "event=STOP_LOSS leg=SHORT_PE") && all_flat(env),
              "side stop x2.5: CE stops at 2.5x the fill");
    }
    {
        FakeEnvironment env;
        env.start_minute = 14 * 60;
        const int code = run_hooked_with(env, {"--side-stop-mult=2.5"}, [](FakeEnvironment& e) {
            if (e.venue.orders.size() >= 4) {
                e.ltps[601] = 20000;
                e.venue.price[ins_short_ce] = 20000;
            }
        });
        check(code == condor_exit_pass && !contains(env.all_output(), "event=STOP_LOSS"),
              "side stop x2.5: 2.0x the fill no longer stops");
    }
}

void add_25050(FakeEnvironment& env)
{
    env.files["syn/dhan.csv"] += "605,UNDX,OPTX,2026-10-13,25050,C,65,0.05\n"
                                 "606,UNDX,OPTX,2026-10-13,25050,P,65,0.05\n";
    env.files["syn/xts.csv"] += "9605,UNDX,OPTX,2026-10-13,25050,C,65,0.05\n"
                                "9606,UNDX,OPTX,2026-10-13,25050,P,65,0.05\n";
    env.ltps[605] = 7500;
    env.ltps[606] = 11500;
    env.venue.price[9605] = 7500;
    env.venue.price[9606] = 11500;
}

void test_trend_atm_override()
{
    g_mode = "--mode=DOWN";
    {
        FakeEnvironment env;
        add_25050(env);
        std::vector<std::string> a = live_args();
        a.emplace_back("--atm-strike=25050");
        a.emplace_back("--hedge-ce-strike=26000");
        a.emplace_back("--hedge-pe-strike=24000");
        const int code = run_cli(env, a);
        const std::string all = env.all_output();
        check(code == condor_exit_pass && env.venue.orders.size() == 8 &&
                  count_orders(env.venue, 9605, false) == 1 &&
                  count_orders(env.venue, 9606, false) == 1 &&
                  count_orders(env.venue, ins_short_ce, false) == 0 && env.venue.net(9605) == 0 &&
                  env.venue.net(9606) == 0 &&
                  contains(all, "atm_paise=2505000 atm_method=OVERRIDE engine_atm_paise=2500000") &&
                  contains(all, "leg=SHORT_CE strike_paise=2505000") &&
                  contains(all, "leg=SHORT_PE strike_paise=2505000"),
              "atm override: both shorts at 25050 (engine chose 25000); traded and flat");
    }
    {
        FakeEnvironment env;
        add_25050(env);
        std::vector<std::string> a = live_args();
        a.emplace_back("--atm-strike=25200");  // 200 points from the engine's 25000.
        check(run_cli(env, a) == condor_exit_refused && env.credential_reads == 0 &&
                  env.venue.requests.empty() &&
                  contains(env.all_output(), "argument_error=ATM_STRIKE_OUT_OF_RANGE"),
              "atm override: more than 100 points away refused (exit 2, nothing sent)");
    }
    {
        FakeEnvironment env;
        std::vector<std::string> a = live_args();
        a.emplace_back("--atm-strike=25100");  // 100 points: in range, not in the masters.
        check(run_cli(env, a) == condor_exit_refused && env.credential_reads == 0 &&
                  env.venue.requests.empty() &&
                  contains(env.all_output(), "argument_error=ATM_STRIKE_NOT_IN_MASTER"),
              "atm override: a strike not in the masters refused (exit 2, nothing sent)");
    }
    {
        FakeEnvironment env;
        std::vector<std::string> a = live_args();
        a.emplace_back("--atm-strike=25025");
        check(run_cli(env, a) == condor_exit_refused && env.venue.requests.empty(),
              "atm override: off the 50-point grid refused (exit 2, nothing sent)");
    }
    {
        FakeEnvironment env;
        add_25050(env);
        std::vector<std::string> a = common_args();
        a.push_back(g_mode);
        a.emplace_back("--dry-run");
        a.emplace_back("--atm-strike=24950");  // 50 below; not in the masters.
        check(run_cli(env, a) == condor_exit_refused &&
                  contains(env.all_output(), "ATM_STRIKE_NOT_IN_MASTER"),
              "atm override: checked in a dry run too");
    }
}

void test_refusals()
{
    g_mode = "--mode=DOWN";
    {
        FakeEnvironment env;
        env.files["syn/state.json"] = R"({"phase":"OPEN","legs":[]})";
        check(run_cli(env, live_args()) == condor_exit_refused && env.credential_reads == 0 &&
                  contains(env.all_output(), "state_error=OPEN_STATE_FOUND"),
              "refusal: a state file not FLAT blocks a new start");
    }
    for (const std::uint32_t minute : {9U * 60U + 10U, 15U * 60U + 15U}) {
        FakeEnvironment env;
        env.start_minute = minute;
        check(run_cli(env, live_args()) == condor_exit_refused && env.credential_reads == 0 &&
                  contains(env.all_output(), "window_error=OUTSIDE_ENTRY_WINDOW"),
              "refusal: no entry before 09:15 or from the exit time on");
    }
    {
        FakeEnvironment env;
        std::vector<std::string> a = live_args();
        a.emplace_back("--hedge-ce-strike=24000");  // Below ATM.
        check(run_cli(env, a) == condor_exit_setup_failed && env.credential_reads == 0 &&
                  contains(env.all_output(), "HEDGE_STRIKE_OUT_OF_RANGE"),
              "refusal: CE hedge strike must be above ATM");
    }
    {
        FakeEnvironment env;
        env.venue.session_status = 401;
        check(run_cli(env, live_args()) == condor_exit_failed && env.venue.orders.empty(),
              "refusal: failed login places nothing");
    }
}


void test_kill_switch()
{
    {
        FakeEnvironment env;
        g_mode = "--mode=DOWN";
        env.config.set("LT_KILL_SWITCH_FILE", "syn/kill.json");
        env.files["syn/kill.json"] = R"({"date":"2026-10-07","reason":"MTM_CAP"})";
        check(run_cli(env, live_args()) == condor_exit_refused && env.credential_reads == 0 &&
                  env.venue.requests.empty() && contains(env.all_output(), "KILL_SWITCH_ACTIVE"),
              "kill switch: active today -> no entry, no credential, no request");
    }
    {
        FakeEnvironment env;
        g_mode = "--mode=DOWN";
        env.config.set("LT_KILL_SWITCH_FILE", "syn/kill.json");
        env.files["syn/kill.json"] = R"({"date":"2026-10-06","reason":"MANUAL"})";
        env.venue.never_fill = {ins_hedge_ce, ins_hedge_pe};
        check(run_cli(env, live_args()) != condor_exit_refused,
              "kill switch: yesterday's file does not block today");
    }
    {
        FakeEnvironment env;
        g_mode = "--mode=DOWN";
        env.start_minute = 14 * 60;
        env.config.set("LT_KILL_SWITCH_FILE", "syn/kill.json");
        const int code = run_hooked(env, [](FakeEnvironment& e) {
            if (e.venue.orders.size() >= 4 && e.files.count("syn/kill.json") == 0) {
                e.files["syn/kill.json"] = R"({"date":"2026-10-07","reason":"MTM_CAP"})";
            }
        });
        const std::string all = env.all_output();
        check(code == condor_exit_pass && contains(all, "trend event=KILL_SWITCH") &&
                  !contains(all, "event=TIME_EXIT") && env.venue.net(ins_short_ce) == 0 && env.venue.net(ins_short_pe) == 0 &&
                  env.venue.net(ins_hedge_ce) == 0 && env.venue.net(ins_hedge_pe) == 0,
              "kill switch: trips mid-run -> every leg squared off, flat, exit 0");
    }
}

void test_stale_alert_only()
{
    FakeEnvironment env;
    g_mode = "--mode=DOWN";
    env.start_minute = 14 * 60;
    env.config.set("LT_STALE_ACTION", "ALERT");
    const int code = run_hooked(env, [](FakeEnvironment& e) {
        if (e.venue.orders.size() >= 4 && !e.frozen_at_ns) {
            e.frozen_at_ns = e.utc_now_ns();  // The recorder stops writing.
        }
    });
    const std::string all = env.all_output();
    check(code == condor_exit_pass && contains(all, "trend event=FEED_STALE action=ALERT_ONLY") &&
              contains(all, "event=TIME_EXIT") &&
              all.find("event=FEED_STALE") == all.rfind("event=FEED_STALE") && env.venue.net(ins_short_ce) == 0 && env.venue.net(ins_short_pe) == 0 &&
              env.venue.net(ins_hedge_ce) == 0 && env.venue.net(ins_hedge_pe) == 0,
          "stale alert: logged once, the run keeps holding until the time exit, then flat");
}

void test_stale_feed_exit()
{
    FakeEnvironment env;
    g_mode = "--mode=DOWN";
    env.start_minute = 14 * 60;
    const int code = run_hooked(env, [](FakeEnvironment& e) {
        if (e.venue.orders.size() >= 4 && !e.frozen_at_ns) {
            e.frozen_at_ns = e.utc_now_ns();
        }
    });
    const std::string all = env.all_output();
    check(code == condor_exit_pass && contains(all, "trend event=FEED_STALE") &&
              !contains(all, "event=TIME_EXIT") && env.venue.net(ins_short_ce) == 0 && env.venue.net(ins_short_pe) == 0 &&
              env.venue.net(ins_hedge_ce) == 0 && env.venue.net(ins_hedge_pe) == 0,
          "stale (default EXIT): squared off on a stale snapshot, flat");
}

void test_stale_backup_feed()
{
    FakeEnvironment env;
    g_mode = "--mode=DOWN";
    env.start_minute = 14 * 60;
    env.config.set("LT_LTP_BACKUP_FILE", "syn/ltp_backup.json");
    env.backup_live = true;
    const int code = run_hooked(env, [](FakeEnvironment& e) {
        if (e.venue.orders.size() >= 4 && !e.frozen_at_ns) {
            e.frozen_at_ns = e.utc_now_ns();
        }
    });
    const std::string all = env.all_output();
    check(code == condor_exit_pass && contains(all, "trend event=FEED_BACKUP") &&
              !contains(all, "event=FEED_STALE") && contains(all, "event=TIME_EXIT"),
          "backup feed: quotes switch to the backup file, no stale event");
}

void test_stale_action_invalid()
{
    FakeEnvironment env;
    g_mode = "--mode=DOWN";
    env.config.set("LT_STALE_ACTION", "MAYBE");
    const int code = run_cli(env, live_args());
    check(code == condor_exit_setup_failed && env.venue.orders.empty(),
          "stale action: an unknown value is refused before any order");
}

void test_operator_exit_key()
{
    FakeEnvironment env;
    g_mode = "--mode=DOWN";
    env.start_minute = 14 * 60;
    env.exit_after_orders = 4;
    const int code = run_cli(env, live_args());
    const std::string all = env.all_output();
    check(code == condor_exit_pass && contains(all, "trend event=OPERATOR_EXIT") &&
              !contains(all, "event=TIME_EXIT") && env.venue.net(ins_short_ce) == 0 && env.venue.net(ins_short_pe) == 0 &&
              env.venue.net(ins_hedge_ce) == 0 && env.venue.net(ins_hedge_pe) == 0,
          "operator exit: x squares off this run and ends flat");
}

// Strategy 28: 7 CE + 7 PE in one run on the NEXT expiry (--expiry-rank=1); lots cap 9.
void test_strategy28_next_expiry()
{
    const std::string saved_mode = g_mode;
    g_mode = "--mode=DOWN";
    for (const char* lots : {"7", "9"}) {
        std::vector<std::string> a = live_args();
        a.emplace_back(std::string{"--ce-lots="} + lots);
        a.emplace_back(std::string{"--pe-lots="} + lots);
        a.emplace_back("--expiry-rank=1");
        std::vector<std::string_view> v(a.begin(), a.end());
        const auto r = parse_trend_arguments(v);
        const auto* o = std::get_if<TrendOptions>(&r);
        const std::uint64_t n = static_cast<std::uint64_t>(lots[0] - '0');
        check(o && o->ce_lots == n && o->pe_lots == n && o->expiry_rank == 1,
              std::string{"strategy 28: --ce-lots="} + lots + " --pe-lots=" + lots + " --expiry-rank=1 accepted");
    }
    for (const char* bad : {"--expiry-rank=2", "--expiry-rank=x", "--expiry-rank=", "--expiry-rank"}) {
        std::vector<std::string> a = live_args();
        a.emplace_back(bad);
        std::vector<std::string_view> v(a.begin(), a.end());
        const auto r = parse_trend_arguments(v);
        const auto* f = std::get_if<DrillArgFailure>(&r);
        check(f && f->kind == DrillArgError::INVALID_VALUE && f->flag == flag_trend_expiry_rank,
              std::string{"strategy 28: refused "} + bad);
    }
    {
        std::vector<std::string> a = live_args();
        a.emplace_back("--expiry-rank=1");
        a.emplace_back("--expiry-rank=1");
        std::vector<std::string_view> v(a.begin(), a.end());
        const auto r = parse_trend_arguments(v);
        const auto* f = std::get_if<DrillArgFailure>(&r);
        check(f && f->kind == DrillArgError::DUPLICATE && f->flag == flag_trend_expiry_rank,
              "strategy 28: duplicate --expiry-rank refused");
    }
    {
        FakeEnvironment env;  // 2026-10-20 is only in the Dhan master: no next expiry in both.
        std::vector<std::string> a = live_args();
        a.emplace_back("--expiry-rank=1");
        check(run_cli(env, a) == condor_exit_setup_failed && env.venue.orders.empty() &&
                  contains(env.all_output(), "EXPIRY_NOT_FOUND"),
              "strategy 28: rank 1 without a next expiry in both masters refused, nothing sent");
    }
    {
        FakeEnvironment env;
        env.files["syn/dhan.csv"] += "613,UNDX,OPTX,2026-10-20,26000,C,65,0.05\n"
                                     "614,UNDX,OPTX,2026-10-20,24000,P,65,0.05\n";
        env.files["syn/xts.csv"] += "9611,UNDX,OPTX,2026-10-20,25000,C,65,0.05\n"
                                    "9612,UNDX,OPTX,2026-10-20,25000,P,65,0.05\n"
                                    "9613,UNDX,OPTX,2026-10-20,26000,C,65,0.05\n"
                                    "9614,UNDX,OPTX,2026-10-20,24000,P,65,0.05\n";
        env.ltps[611] = 15000;
        env.ltps[612] = 14000;
        env.ltps[613] = 200;
        env.ltps[614] = 210;
        env.venue.price[9611] = 15000;
        env.venue.price[9612] = 14000;
        env.venue.price[9613] = 200;
        env.venue.price[9614] = 210;
        std::vector<std::string> a = live_args();
        a.emplace_back("--ce-lots=7");
        a.emplace_back("--pe-lots=7");
        a.emplace_back("--expiry-rank=1");
        a.emplace_back("--hedge-ce-strike=26000");
        a.emplace_back("--hedge-pe-strike=24000");
        const int code = run_cli(env, a);
        const std::string all = env.all_output();
        bool sizes = true;
        bool next_only = true;
        for (const VenueOrder& o : env.venue.orders) {
            sizes = sizes && o.qty == 455u;
            next_only = next_only && o.ins >= 9611 && o.ins <= 9614;
        }
        check(code == condor_exit_pass && env.venue.orders.size() == 8 && sizes && next_only &&
                  count_orders(env.venue, 9611, false) == 1 && count_orders(env.venue, 9612, false) == 1 &&
                  env.venue.net(9611) == 0 && env.venue.net(9612) == 0 && env.venue.net(9613) == 0 &&
                  env.venue.net(9614) == 0 && contains(all, "expiry=2026-10-20 expiry_rank=1"),
              "strategy 28: 7 CE + 7 PE (455 each) and hedges on the next expiry, one run, ends flat");
    }
    {
        FakeEnvironment env;
        const int code = run_cli(env, live_args());
        check(code == condor_exit_pass && contains(env.all_output(), "expiry=2026-10-13 expiry_rank=0"),
              "strategy 28: default is still the nearest expiry (rank 0)");
    }
    g_mode = saved_mode;
}

// Strategy 29: --pe-shift-steps moves only the PE short.
void test_strategy29_pe_shift()
{
    const std::string saved_mode = g_mode;
    g_mode = "--mode=UP";
    for (const auto& [arg, want] : {std::pair{"--pe-shift-steps=1", 1}, std::pair{"--pe-shift-steps=+1", 1},
                                    std::pair{"--pe-shift-steps=-3", -3}, std::pair{"--pe-shift-steps=0", 0}}) {
        std::vector<std::string> a = live_args();
        a.emplace_back(arg);
        std::vector<std::string_view> v(a.begin(), a.end());
        const auto r = parse_trend_arguments(v);
        const auto* o = std::get_if<TrendOptions>(&r);
        check(o && o->pe_shift_steps == want, std::string{"strategy 29: "} + arg + " accepted");
    }
    for (const char* bad : {"--pe-shift-steps=4", "--pe-shift-steps=-4", "--pe-shift-steps=x", "--pe-shift-steps=",
                            "--pe-shift-steps"}) {
        std::vector<std::string> a = live_args();
        a.emplace_back(bad);
        std::vector<std::string_view> v(a.begin(), a.end());
        const auto r = parse_trend_arguments(v);
        const auto* f = std::get_if<DrillArgFailure>(&r);
        check(f && f->kind == DrillArgError::INVALID_VALUE && f->flag == flag_pe_shift,
              std::string{"strategy 29: refused "} + bad);
    }
    {
        std::vector<std::string> a = live_args();
        a.emplace_back("--pe-shift-steps=1");
        a.emplace_back("--pe-shift-steps=1");
        std::vector<std::string_view> v(a.begin(), a.end());
        const auto r = parse_trend_arguments(v);
        const auto* f = std::get_if<DrillArgFailure>(&r);
        check(f && f->kind == DrillArgError::DUPLICATE && f->flag == flag_pe_shift,
              "strategy 29: duplicate --pe-shift-steps refused");
    }
    {
        FakeEnvironment env;
        add_25050(env);
        std::vector<std::string> a = live_args();
        a.emplace_back("--ce-lots=7");
        a.emplace_back("--pe-lots=7");
        a.emplace_back("--pe-shift-steps=1");
        const int code = run_cli(env, a);
        const std::string all = env.all_output();
        bool sizes = true;
        for (const VenueOrder& o : env.venue.orders) {
            sizes = sizes && o.qty == 455u;
        }
        check(code == condor_exit_pass && env.venue.orders.size() == 8 && sizes &&
                  count_orders(env.venue, ins_short_ce, false) == 1 && count_orders(env.venue, 9606, false) == 1 &&
                  count_orders(env.venue, ins_short_pe, false) == 0 && count_orders(env.venue, 9605, false) == 0 &&
                  env.venue.net(ins_short_ce) == 0 && env.venue.net(9606) == 0 &&
                  contains(all, "pe_shift_steps=1") && contains(all, "leg=SHORT_CE strike_paise=2500000") &&
                  contains(all, "leg=SHORT_PE strike_paise=2505000"),
              "strategy 29: 7 CE at ATM 25000 + 7 PE at ATM+50 25050, traded and flat");
    }
    {
        FakeEnvironment env;
        const int code = run_cli(env, live_args());
        check(code == condor_exit_pass && contains(env.all_output(), "pe_shift_steps=0") &&
                  contains(env.all_output(), "leg=SHORT_PE strike_paise=2500000"),
              "strategy 29: default PE short stays at ATM");
    }
    g_mode = saved_mode;
}

void test_strategy11_options()
{
    const std::string saved_mode = g_mode;
    g_mode = "--mode=UP";
    {
        std::vector<std::string> a = live_args();
        a.emplace_back("--ce-lots=3");
        a.emplace_back("--pe-lots=6");
        a.emplace_back("--short-shift-steps=+1");
        std::vector<std::string_view> v(a.begin(), a.end());
        const auto r = parse_trend_arguments(v);
        const auto* o = std::get_if<TrendOptions>(&r);
        check(o && o->ce_lots == std::uint64_t{3} && o->pe_lots == std::uint64_t{6} &&
                  o->short_shift_steps == 1,
              "strategy 11: --ce-lots=3 --pe-lots=6 --short-shift-steps=+1 accepted");
    }
    const std::pair<std::string, std::string_view> bad[] = {
        {"--ce-lots=10", flag_ce_lots}, {"--ce-lots=0", flag_ce_lots},
        {"--short-shift-steps=4", flag_short_shift}, {"--short-shift-steps=x", flag_short_shift}};
    for (const auto& [arg, flag] : bad) {
        std::vector<std::string> a = live_args();
        a.push_back(arg);
        a.emplace_back(flag == flag_ce_lots ? "--pe-lots=6" : "--pe-lots=6");
        if (flag != flag_ce_lots) {
            a.emplace_back("--ce-lots=3");
        }
        std::vector<std::string_view> v(a.begin(), a.end());
        const auto r = parse_trend_arguments(v);
        const auto* f = std::get_if<DrillArgFailure>(&r);
        check(f && f->kind == DrillArgError::INVALID_VALUE && f->flag == flag,
              "strategy 11: refused " + arg);
    }
    {
        std::vector<std::string> a = live_args();
        a.emplace_back("--ce-lots=3");
        std::vector<std::string_view> v(a.begin(), a.end());
        const auto r = parse_trend_arguments(v);
        const auto* f = std::get_if<DrillArgFailure>(&r);
        check(f && f->kind == DrillArgError::INCOMPLETE && f->flag == flag_pe_lots,
              "strategy 11: --ce-lots without --pe-lots refused");
    }
    {
        FakeEnvironment env;
        env.files["syn/dhan.csv"] += "605,UNDX,OPTX,2026-10-13,25050,C,65,0.05\n"
                                     "606,UNDX,OPTX,2026-10-13,25050,P,65,0.05\n";
        env.files["syn/xts.csv"] += "9605,UNDX,OPTX,2026-10-13,25050,C,65,0.05\n"
                                    "9606,UNDX,OPTX,2026-10-13,25050,P,65,0.05\n";
        env.ltps[605] = 7500;
        env.ltps[606] = 11500;
        env.venue.price[9605] = 7500;
        env.venue.price[9606] = 11500;
        std::vector<std::string> a = live_args();
        a.emplace_back("--ce-lots=3");
        a.emplace_back("--pe-lots=6");
        a.emplace_back("--short-shift-steps=1");
        const int code = run_cli(env, a);
        bool sizes = true;
        bool strikes = true;
        bool pe_short_seen = false;
        for (const VenueOrder& o : env.venue.orders) {
            const bool ce = o.ins == ins_hedge_ce || o.ins == 9605;
            sizes = sizes && o.qty == (ce ? 195u : 390u);
            strikes = strikes && o.ins != ins_short_ce && o.ins != ins_short_pe;
            if (o.ins == 9606) { pe_short_seen = true; }
        }
        check(code == condor_exit_pass && env.venue.orders.size() == 8 && sizes && strikes && pe_short_seen,
              "strategy 11: CE 195 / PE 390 on every order, both shorts one strike above ATM");
        if (code != condor_exit_pass || env.venue.orders.size() != 8) {
            std::fputs(env.all_output().c_str(), stdout);
        }
    }
    g_mode = saved_mode;
}

void test_strategy17_strangle()
{
    const std::string saved_mode = g_mode;
    g_mode = "--mode=UP";
    const std::pair<std::string, DrillArgError> bad[] = {
        {"--strangle-steps=4", DrillArgError::INVALID_VALUE}, {"--strangle-steps=-1", DrillArgError::INVALID_VALUE},
        {"--strangle-steps=x", DrillArgError::INVALID_VALUE}, {"--strangle-steps", DrillArgError::INVALID_VALUE}};
    for (const auto& [arg, kind] : bad) {
        std::vector<std::string> a = live_args();
        a.push_back(arg);
        std::vector<std::string_view> v(a.begin(), a.end());
        const auto r = parse_trend_arguments(v);
        const auto* f = std::get_if<DrillArgFailure>(&r);
        check(f && f->kind == kind && f->flag == flag_strangle_steps, "strategy 17: refused " + arg);
    }
    {
        std::vector<std::string> a = live_args();
        a.emplace_back("--strangle-steps=1");
        a.emplace_back("--strangle-steps=1");
        std::vector<std::string_view> v(a.begin(), a.end());
        const auto r = parse_trend_arguments(v);
        const auto* f = std::get_if<DrillArgFailure>(&r);
        check(f && f->kind == DrillArgError::DUPLICATE && f->flag == flag_strangle_steps,
              "strategy 17: duplicate --strangle-steps refused");
    }
    {
        std::vector<std::string> a = live_args();
        std::vector<std::string_view> v(a.begin(), a.end());
        const auto r = parse_trend_arguments(v);
        const auto* o = std::get_if<TrendOptions>(&r);
        check(o && o->strangle_steps == 0, "strategy 17: --strangle-steps defaults to 0 (shorts at one strike)");
    }
    {
        // Spot 25012.40 -> ATM 25000: SELL 4 lots CE 25050 + 4 lots PE 24950, hedges 26000 C / 24000 P.
        FakeEnvironment env;
        env.files["syn/dhan.csv"] += "605,UNDX,OPTX,2026-10-13,25050,C,65,0.05\n"
                                     "607,UNDX,OPTX,2026-10-13,24950,P,65,0.05\n";
        env.files["syn/xts.csv"] += "9605,UNDX,OPTX,2026-10-13,25050,C,65,0.05\n"
                                    "9607,UNDX,OPTX,2026-10-13,24950,P,65,0.05\n";
        env.ltps[605] = 7500;
        env.ltps[607] = 7000;
        env.venue.price[9605] = 7500;
        env.venue.price[9607] = 7000;
        std::vector<std::string> a = live_args();
        a.emplace_back("--ce-lots=4");
        a.emplace_back("--pe-lots=4");
        a.emplace_back("--strangle-steps=1");
        const int code = run_cli(env, a);
        const std::string all = env.all_output();
        bool sizes = true;
        bool ce_seen = false;
        bool pe_seen = false;
        for (const VenueOrder& o : env.venue.orders) {
            sizes = sizes && o.qty == 260u;
            ce_seen = ce_seen || o.ins == 9605;
            pe_seen = pe_seen || o.ins == 9607;
            sizes = sizes && o.ins != ins_short_ce && o.ins != ins_short_pe;
        }
        check(code == condor_exit_pass && env.venue.orders.size() == 8 && sizes && ce_seen && pe_seen &&
                  env.venue.net(9605) == 0 && env.venue.net(9607) == 0 &&
                  contains(all, "leg=SHORT_CE strike_paise=2505000 qty=260") &&
                  contains(all, "leg=SHORT_PE strike_paise=2495000 qty=260"),
              "strategy 17: 260 on every order, CE short ATM + 50, PE short ATM - 50, ends flat");
        if (code != condor_exit_pass || env.venue.orders.size() != 8) {
            std::fputs(all.c_str(), stdout);
        }
    }
    g_mode = saved_mode;
}

// LIVE-TR-025: --adopt-state takes back a run released overnight. Shorts 25000 C/P, hedges 26000 C / 24000 P, 5 lots each.
std::string adopt_json(std::string_view phase = "OPEN", std::uint64_t short_ce_xts = 9601, std::uint64_t qty = 325,
                       std::string_view expiry = "2026-10-13")
{
    const auto leg = [&](std::string_view role, std::uint64_t strike, std::string_view type, std::uint64_t xts,
                         std::uint64_t dhan, std::uint64_t entry) {
        return std::string{R"({"role":")"} + std::string{role} + R"(","expiry":")" + std::string{expiry} +
               R"(","strike_paise":)" + std::to_string(strike) + R"(,"option_type":")" + std::string{type} +
               R"(","xts_instrument_id":)" + std::to_string(xts) + R"(,"dhan_security_id":)" + std::to_string(dhan) +
               R"(,"open_qty":)" + std::to_string(qty) + R"(,"entry_paise":)" + std::to_string(entry) +
               R"(,"stop_paise":0})";
    };
    return std::string{R"({"schema":"condor_active_state/1","phase":")"} + std::string{phase} +
           R"(","updated_utc_ns":1791200000000000000,"legs":[)" + leg("HEDGE_CE", 2600000, "CALL", 9603, 603, 200) +
           "," + leg("HEDGE_PE", 2400000, "PUT", 9604, 604, 257) + "," +
           leg("SHORT_CE", 2500000, "CALL", short_ce_xts, 601, 10500) + "," +
           leg("SHORT_PE", 2500000, "PUT", 9602, 602, 9100) + "]}";
}

std::vector<std::string> adopt_args(bool dry = false)
{
    std::vector<std::string> a = dry ? common_args() : live_args();
    if (dry) {
        a.emplace_back("--dry-run");
        a.push_back(g_mode);
    }
    a.emplace_back("--ce-lots=5");
    a.emplace_back("--pe-lots=5");
    a.emplace_back("--adopt-state=syn/released.json");
    return a;
}

void test_adopt_state()
{
    const std::string saved_mode = g_mode;
    g_mode = "--mode=UP";
    {
        std::vector<std::string> a = live_args();
        a.emplace_back("--adopt-state=syn/released.json");
        std::vector<std::string_view> v(a.begin(), a.end());
        const auto r = parse_trend_arguments(v);
        const auto* o = std::get_if<TrendOptions>(&r);
        check(o && o->adopt_state == std::string{"syn/released.json"}, "adopt: --adopt-state=<file> accepted");
    }
    for (const char* bad : {"--adopt-state=", "--adopt-state"}) {
        std::vector<std::string> a = live_args();
        a.emplace_back(bad);
        std::vector<std::string_view> v(a.begin(), a.end());
        const auto r = parse_trend_arguments(v);
        const auto* f = std::get_if<DrillArgFailure>(&r);
        check(f && f->kind == DrillArgError::INVALID_VALUE && f->flag == flag_adopt_state,
              std::string{"adopt: refused "} + bad);
    }
    {
        std::vector<std::string> a = live_args();
        a.emplace_back("--adopt-state=syn/a.json");
        a.emplace_back("--adopt-state=syn/b.json");
        std::vector<std::string_view> v(a.begin(), a.end());
        const auto r = parse_trend_arguments(v);
        const auto* f = std::get_if<DrillArgFailure>(&r);
        check(f && f->kind == DrillArgError::DUPLICATE && f->flag == flag_adopt_state,
              "adopt: duplicate --adopt-state refused");
    }
    {
        // Full run: no entry order; the time exit buys back both shorts and sells both hedges at 325 each.
        FakeEnvironment env;
        env.files["syn/released.json"] = adopt_json();
        const int code = run_cli(env, adopt_args());
        const std::string all = env.all_output();
        bool sizes = true;
        for (const VenueOrder& o : env.venue.orders) {
            sizes = sizes && o.qty == 325u;
        }
        // Realised: shorts (105.00 - 100.00) + (91.00 - 90.00), hedges (1.50 - 2.00) + (1.60 - 2.57), x 325.
        check(code == condor_exit_pass && env.venue.orders.size() == 4 && sizes &&
                  count_orders(env.venue, ins_short_ce, true) == 1 && count_orders(env.venue, ins_short_pe, true) == 1 &&
                  count_orders(env.venue, ins_short_ce, false) == 0 && count_orders(env.venue, ins_short_pe, false) == 0 &&
                  count_orders(env.venue, ins_hedge_ce, false) == 1 && count_orders(env.venue, ins_hedge_pe, false) == 1 &&
                  env.venue.net(ins_short_ce) == 325 && env.venue.net(ins_short_pe) == 325 &&
                  env.venue.net(ins_hedge_ce) == -325 && env.venue.net(ins_hedge_pe) == -325 &&
                  contains(all, "adopt=YES_NO_ENTRY") &&
                  contains(all, "trend event=ADOPTED leg=SHORT_CE side=SELL filled=325 avg_paise=10500") &&
                  contains(all, "trend event=ADOPTED leg=HEDGE_PE side=BUY filled=325 avg_paise=257") &&
                  contains(all, "trend event=TIME_EXIT") && contains(all, "realised_paise=147225") &&
                  read_condor_state_phase(env.state()) == std::string{"FLAT"},
              "adopt: no entry, holds the file's 325 x 4 at its entry prices, time exit squares off, flat, realised");
        if (code != condor_exit_pass || env.venue.orders.size() != 4) {
            std::fputs(all.c_str(), stdout);
        }
    }
    {
        // The Exit button path: the run kill file written while holding squares off every adopted leg.
        FakeEnvironment env;
        env.start_minute = 14 * 60;
        env.files["syn/released.json"] = adopt_json();
        const int code = run_hooked_with(
            env, {"--ce-lots=5", "--pe-lots=5", "--adopt-state=syn/released.json", "--LT_RUN_KILL_FILE=syn/run_kill.json"},
            [](FakeEnvironment& e) {
                if (read_condor_state_phase(e.state()) == std::string{"OPEN"} && e.files.count("syn/run_kill.json") == 0) {
                    e.files["syn/run_kill.json"] = R"({"date":"2026-10-07","reason":"OWNER_EXIT"})";
                }
            });
        const std::string all = env.all_output();
        check(code == condor_exit_pass && contains(all, "trend event=RUN_KILL") && !contains(all, "event=TIME_EXIT") &&
                  env.venue.orders.size() == 4 && env.venue.net(ins_short_ce) == 325 &&
                  env.venue.net(ins_hedge_pe) == -325 && read_condor_state_phase(env.state()) == std::string{"FLAT"},
              "adopt: run kill (Exit button) while holding -> every adopted leg squared off, flat");
    }
    {
        FakeEnvironment env;
        env.files["syn/released.json"] = adopt_json();
        const int code = run_cli(env, adopt_args(true));
        const std::string all = env.all_output();
        check(code == condor_exit_pass && env.venue.requests.empty() && env.credential_reads == 0 &&
                  env.state().empty() && contains(all, "adopt=YES_NO_ENTRY") &&
                  contains(all, "leg=SHORT_CE strike_paise=2500000 qty=325 lots=5 adopted_entry_paise=10500"),
              "adopt: dry run prints the adopted legs, nothing sent, no state");
    }
    const struct {
        std::string name;
        std::function<void(FakeEnvironment&, std::vector<std::string>&)> setup;
        std::string kind;
    } refusals[] = {
        {"missing file", [](FakeEnvironment&, std::vector<std::string>&) {}, "file=ADOPT"},
        {"phase FLAT", [](FakeEnvironment& e, std::vector<std::string>&) { e.files["syn/released.json"] = adopt_json("FLAT"); },
         "ADOPT_STATE_NOT_OPEN"},
        {"not a state file", [](FakeEnvironment& e, std::vector<std::string>&) { e.files["syn/released.json"] = "{}"; },
         "ADOPT_STATE_UNREADABLE"},
        {"id differs from the master",
         [](FakeEnvironment& e, std::vector<std::string>&) { e.files["syn/released.json"] = adopt_json("OPEN", 9999); },
         "ADOPT_ID_MISMATCH"},
        {"quantity differs from the lots",
         [](FakeEnvironment& e, std::vector<std::string>&) { e.files["syn/released.json"] = adopt_json("OPEN", 9601, 455); },
         "ADOPT_QTY_MISMATCH"},
        {"other expiry",
         [](FakeEnvironment& e, std::vector<std::string>&) {
             e.files["syn/released.json"] = adopt_json("OPEN", 9601, 325, "2026-10-20");
         },
         "ADOPT_EXPIRY_MISMATCH"},
        {"adopt file is the state file",
         [](FakeEnvironment& e, std::vector<std::string>& a) {
             e.files["syn/released.json"] = adopt_json();
             a.back() = "--adopt-state=syn/state.json";
         },
         "ADOPT_PATH_INVALID"},
        {"new state file not flat",
         [](FakeEnvironment& e, std::vector<std::string>&) {
             e.files["syn/state.json"] = adopt_json();
             e.files["syn/released.json"] = adopt_json();
         },
         "OPEN_STATE_FOUND"},
    };
    for (const auto& r : refusals) {
        FakeEnvironment env;
        std::vector<std::string> a = adopt_args();
        r.setup(env, a);
        const int code = run_cli(env, a);
        check(code != condor_exit_pass && env.venue.orders.empty() && env.credential_reads == 0 &&
                  contains(env.all_output(), r.kind),
              "adopt: refused (" + r.name + "), nothing sent, no credential");
    }
    {
        FakeEnvironment env;  // A normal run is unchanged: entry orders are sent.
        const int code = run_cli(env, live_args());
        check(code == condor_exit_pass && contains(env.all_output(), "adopt=NO") && env.venue.orders.size() == 8,
              "adopt: without --adopt-state the run enters as before");
    }
    g_mode = saved_mode;
}

}  // namespace

int main()
{
    test_quantities();
    test_strategy11_options();
    test_strategy17_strangle();
    test_mark_to_market();
    test_arguments();
    test_dry_run("--mode=DOWN");
    test_dry_run("--mode=UP");
    test_pass_time_exit("--mode=DOWN");
    test_pass_time_exit("--mode=UP");
    test_stop_loss_one_side();
    test_profit_target();
    test_target_not_reached_below();
    test_hedge_not_filled();
    test_short_not_filled();
    test_tr017_trend_arguments();
    test_trend_uncertain_found();
    test_trend_uncertain_absent();
    test_trend_uncertain_unreadable();
    test_trend_book_read_fails_once();
    test_trend_reprice_second_try();
    test_trend_reprice_beyond_slip();
    test_trend_reprice_partial();
    test_trend_run_kill_file();
    test_trend_profit_target_zero();
    test_trend_side_stop_mult();
    test_trend_atm_override();
    test_refusals();
    test_kill_switch();
    test_stale_alert_only();
    test_stale_feed_exit();
    test_stale_backup_feed();
    test_stale_action_invalid();
    test_operator_exit_key();
    test_strategy28_next_expiry();
    test_strategy29_pe_shift();
    test_adopt_state();
    return lt_test::finish("test_trending_fly");
}

