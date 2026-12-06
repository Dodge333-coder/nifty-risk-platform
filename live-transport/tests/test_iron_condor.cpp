// The 5-lot ATM iron condor at its offline boundaries (LIVE-TR-009):
// - pure pricing, rounding, and parsing;
// - the snapshot and state files;
// - command-line parsing and the guard;
// - full runs against an in-memory venue on a fake clock: entry order (hedges
//   before shorts), stop loss per side, chase, time exit, stale feed, entry
//   failures and their unwind, uncertain orders, and the state file;
// - the command-line driver: a dry run or a refusal reads no credential and
//   creates no transport, and nothing outside the allow-list is printed.
// No socket is opened. Hosts are RFC 2606 reserved names; every credential,
// name, id, and value is synthetic.

#include "test_support.hpp"

#include <live_transport/iron_condor.hpp>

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
            if (request.operation == "condor_session") {
                return HttpResponse{session_status, {}, std::string{session_ok}};
            }
            if (request.operation == "condor_place") {
                return place(request);
            }
            if (request.operation == "condor_cancel") {
                const std::size_t at = request.target.find("oid=");
                const std::uint64_t oid = std::stoull(request.target.substr(at + 4));
                for (VenueOrder& o : orders) {
                    if (o.oid == oid && o.state == "S_OPEN") {
                        o.state = "S_CXL";
                    }
                }
                return HttpResponse{200, {}, "{}"};
            }
            if (request.operation == "condor_book") {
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

std::vector<std::string> live_args()
{
    std::vector<std::string> a = common_args();
    for (const std::string& s :
         {std::string{"--execute-condor"}, std::string{"--auth-id=GATE-SYN-089"},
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
    return run_condor_cli(views, env);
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
    return run_condor_cli(views, hooked);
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
// Pure functions
// ---------------------------------------------------------------------------

void test_pricing()
{
    check(condor_atm_strike_paise(2501240) == 2500000 &&
              condor_atm_strike_paise(2502500) == 2505000 &&
              condor_atm_strike_paise(2502499) == 2500000 && !condor_atm_strike_paise(0),
          "pricing: ATM rounds half up to 50 points");
    check(condor_stop_paise(10000) == 20000 && condor_stop_paise(12345) == 24690 &&
              condor_stop_paise(1) == 2,
          "pricing: stop = fill x 2.0, half up");
    check(condor_round_up(10001, 5) == 10005 && condor_round_down(10004, 5) == 10000 &&
              condor_round_down(3, 5) == 5,
          "pricing: tick rounding; down never below one tick");
    check(condor_hedge_entry_limit(std::nullopt, 500, 5) == 500 &&
              condor_hedge_entry_limit(150, 500, 5) == 200 &&
              condor_hedge_entry_limit(480, 500, 5) == 500,
          "pricing: hedge BUY = min(LTP + 0.50, cap); cap without LTP");
    check(condor_short_entry_limit(10000, 5) == 9900 && condor_short_entry_limit(50, 5) == 5 &&
              condor_short_entry_limit(10003, 5) == 9900,
          "pricing: short SELL = max(LTP - 1.00, tick), down to tick");
    check(condor_buyback_limit(22000, 10000, 0, 5) == 22000 &&
              condor_buyback_limit(16000, 10000, 0, 5) == 16300 &&
              condor_buyback_limit(15000, 10000, 0, 5) == 15300 &&
              condor_buyback_limit(16000, 10000, 1, 5) == 16500 &&
              condor_buyback_limit(16001, 10000, 2, 5) == 16505,
          "pricing: buy-back min(LTP + 3, fill x 2.2), then LTP + 5");
    check(condor_hedge_exit_limit(150, 0, 5) == 120 &&
              condor_hedge_exit_limit(std::nullopt, 0, 5) == 5 &&
              condor_hedge_exit_limit(20, 0, 5) == 5 && condor_hedge_exit_limit(150, 1, 5) == 5,
          "pricing: hedge SELL max(LTP - 0.30, 0.05), then 0.05; never a sentinel");
    check(parse_rupees_paise("726.05") == 72605 && parse_rupees_paise("0.05") == 5 &&
              parse_rupees_paise("22776.099609375") == 2277610 &&
              parse_rupees_paise("125") == 12500 && parse_rupees_paise("1.5") == 150 &&
              !parse_rupees_paise("-1") && !parse_rupees_paise("1e3") &&
              !parse_rupees_paise("1.") && !parse_rupees_paise(""),
          "parse: rupees to paise, half up; refuses sign, exponent, empty fraction");
    check(parse_clock_minute("15:15") == 915u && parse_clock_minute("09:20") == 560u &&
              !parse_clock_minute("9:20") && !parse_clock_minute("24:00") &&
              !parse_clock_minute("12:60"),
          "parse: HH:MM");
}

void test_files()
{
    const std::string text = R"({"written_utc_ns":1791281521796708400,"instruments":[)"
                             R"({"security_id":13,"ltp":22776.1},{"security_id":40669,"ltp":726.05},)"
                             R"({"security_id":40670,"ltp":0},{"security_id":"x","ltp":1},)"
                             R"({"security_id":40671,"ltp":1.5},{"security_id":40671,"ltp":2}]})";
    const std::optional<LtpSnapshot> s = parse_ltp_snapshot(text);
    check(s && s->written_utc_ns == 1791281521796708400ULL && s->ltp_paise.at(13) == 2277610 &&
              s->ltp_paise.at(40669) == 72605 && s->ltp_paise.count(40670) == 0 &&
              s->ltp_paise.count(40671) == 0,
          "snapshot: LTPs read; zero, bad, and duplicated ids dropped");
    check(!parse_ltp_snapshot("{\"instruments\":[]}") && !parse_ltp_snapshot("{bad"),
          "snapshot: missing time or malformed JSON refused");

    std::array<CondorLeg, condor_leg_count> legs{};
    legs[2].role = CondorLegRole::SHORT_CE;
    legs[2].open_qty = 130;
    legs[2].entry_paise = 10000;
    legs[2].stop_paise = 20000;
    const std::string state = render_condor_state(CondorPhase::OPEN, legs, 42);
    check(read_condor_state_phase(state) == std::string{"OPEN"} &&
              contains(state, R"("role":"SHORT_CE")") && contains(state, R"("open_qty":130)") &&
              contains(state, R"("stop_paise":20000)"),
          "state: rendered JSON carries phase and legs");
    check(!read_condor_state_phase("not json"), "state: unreadable phase");
}

void test_arguments()
{
    const auto parse = [](const std::vector<std::string>& args) {
        const std::vector<std::string_view> v{args.begin(), args.end()};
        return parse_condor_arguments(v);
    };
    {
        std::vector<std::string> a = common_args();
        a.emplace_back("--dry-run");
        const auto r = parse(a);
        check(std::holds_alternative<CondorOptions>(r) &&
                  !check_condor_guard(std::get<CondorOptions>(r)),
              "arguments: a dry run needs only the files and the tick; no guard");
    }
    {
        const auto r = parse(common_args());
        const auto* f = std::get_if<DrillArgFailure>(&r);
        check(f && f->kind == DrillArgError::INCOMPLETE && f->flag == flag_rest_base_uri,
              "arguments: a live run needs the REST flags");
    }
    {
        const auto r = parse(live_args());
        check(std::holds_alternative<CondorOptions>(r) &&
                  !check_condor_guard(std::get<CondorOptions>(r)),
              "arguments: full live command line accepted, guard passes");
        const CondorOptions& o = std::get<CondorOptions>(r);
        check(o.hedge_distance_paise == 100000 && o.hedge_cap_paise == 300 &&
                  o.exit_minute == 900 && o.stale_limit_s == 60 && o.lots == 2,
              "arguments: defaults 1000 points, Rs 3.00, 15:00, 60 s, 2 lots");
    }
    {
        std::vector<std::string> a = live_args();
        a.emplace_back("--lots=3");
        const auto r = parse(a);
        check(std::holds_alternative<CondorOptions>(r) && std::get<CondorOptions>(r).lots == 3,
              "arguments: --lots=3 accepted");
    }
    {
        std::vector<std::string> a = live_args();
        a.erase(std::find(a.begin(), a.end(), "--execute-condor"));
        const auto r = parse(a);
        check(std::holds_alternative<CondorOptions>(r) &&
                  check_condor_guard(std::get<CondorOptions>(r)) ==
                      DrillGuardRefusal::EXECUTE_FLAG_MISSING,
              "guard: no --execute-condor refused");
    }
    const std::pair<std::string, std::string_view> bad[] = {
        {"--hedge-distance=1025", flag_hedge_distance},
        {"--hedge-distance=50", flag_hedge_distance},
        {"--hedge-max-price=25.00", flag_hedge_max_price},
        {"--exit-time=15:30", flag_exit_time},
        {"--exit-time=09:00", flag_exit_time},
        {"--stale-limit-s=2", flag_stale_limit_s},
        {"--lots=0", flag_condor_lots},
        {"--lots=6", flag_condor_lots},
        {"--lots=10", flag_condor_lots},
        {"--lots=", flag_condor_lots},
        {"--dry-run", flag_dry_run},
    };
    for (const auto& [arg, flag] : bad) {
        std::vector<std::string> a = live_args();
        a.push_back(arg);
        const auto r = parse(a);
        const auto* f = std::get_if<DrillArgFailure>(&r);
        check(f && f->kind == DrillArgError::INVALID_VALUE && f->flag == flag,
              "arguments: refused " + arg);
    }
    {
        std::vector<std::string> a = live_args();
        a.emplace_back("--hedge-distance=800");
        a.emplace_back("--exit-time=14:45");
        const auto r = parse(a);
        check(std::holds_alternative<CondorOptions>(r) &&
                  std::get<CondorOptions>(r).hedge_distance_paise == 80000 &&
                  std::get<CondorOptions>(r).exit_minute == 885,
              "arguments: hedge distance and exit time overridden");
    }
}

// ---------------------------------------------------------------------------
// Driver and runs
// ---------------------------------------------------------------------------

void test_dry_run()
{
    FakeEnvironment env;
    std::vector<std::string> a = common_args();
    a.emplace_back("--dry-run");
    const int code = run_cli(env, a);
    const std::string all = env.all_output();
    check(code == condor_exit_pass && env.credential_reads == 0 && env.transports == 0 &&
              env.venue.requests.empty(),
          "dry run: exit 0, no credential, no transport, no request");
    check(contains(all, "mode=DRY_RUN expiry=2026-10-13 spot_paise=2501240 atm_paise=2500000") &&
              contains(all, "leg=HEDGE_CE strike_paise=2600000 ltp_paise=NONE side=BUY "
                            "limit_paise=300") &&
              contains(all, "leg=HEDGE_PE strike_paise=2400000 ltp_paise=NONE side=BUY") &&
              contains(all, "leg=SHORT_CE strike_paise=2500000 ltp_paise=10000 side=SELL "
                            "limit_paise=9900 stop_if_filled_at_limit_paise=19800") &&
              contains(all, "dry_run=COMPLETE orders=NONE shorts_quoted=YES snapshot_fresh=YES"),
          "dry run: plan printed (nearest expiry, ATM, hedges +-1000, prices)");
    check(env.state().empty(), "dry run: no state written");
    check_no_secrets(env, "dry run");
}

void test_pass_lite_lots()
{
    FakeEnvironment env;
    std::vector<std::string> a = live_args();
    a.emplace_back("--lots=3");
    const int code = run_cli(env, a);
    check(code == condor_exit_pass && env.venue.orders.size() == 8,
          "lite: --lots=3 runs entry and exit (8 orders)");
    bool sizes = true;
    for (const VenueOrder& o : env.venue.orders) {
        sizes = sizes && o.qty == 3 * condor_lot_size && o.filled == 3 * condor_lot_size;
    }
    check(sizes, "lite: every order exactly 195 and fully filled");
    check(env.venue.net(ins_short_ce) == 0 && env.venue.net(ins_short_pe) == 0 &&
              env.venue.net(ins_hedge_ce) == 0 && env.venue.net(ins_hedge_pe) == 0 &&
              read_condor_state_phase(env.state()) == std::string{"FLAT"},
          "lite: flat on every leg, state FLAT");
}

void test_pass_time_exit()
{
    FakeEnvironment env;
    const int code = run_cli(env, live_args());
    const auto seq = order_sequence(env.venue);
    const std::vector<std::pair<std::uint64_t, bool>> expected{
        {ins_hedge_ce, true},  {ins_hedge_pe, true},  {ins_short_ce, false},
        {ins_short_pe, false}, {ins_short_ce, true},  {ins_hedge_ce, false},
        {ins_short_pe, true},  {ins_hedge_pe, false}};
    check(code == condor_exit_pass, "pass: exit 0 after the time exit");
    check(seq == expected,
          "pass: hedges BUY, then shorts SELL; exit short first, then its hedge, per side");
    bool sizes = true;
    for (const VenueOrder& o : env.venue.orders) {
        sizes = sizes && o.qty == condor_quantity && o.filled == condor_quantity;
    }
    check(sizes, "pass: every order exactly 130 and fully filled");
    check(env.venue.orders[0].limit == 300 && env.venue.orders[1].limit == 300 &&
              env.venue.orders[2].limit == 9900 && env.venue.orders[3].limit == 8900,
          "pass: entry limits (hedge cap without LTP; short LTP - 1.00)");
    check(env.venue.orders[5].limit == 5 && env.venue.orders[7].limit == 5,
          "pass: hedge sale at 0.05 without an LTP");
    check(env.venue.net(ins_short_ce) == 0 && env.venue.net(ins_short_pe) == 0 &&
              env.venue.net(ins_hedge_ce) == 0 && env.venue.net(ins_hedge_pe) == 0,
          "pass: flat on every leg");
    check(read_condor_state_phase(env.state()) == std::string{"FLAT"} && env.state_writes > 4,
          "pass: state file ends FLAT");
    const std::string all = env.all_output();
    check(contains(all, "leg=SHORT_CE entry_paise=10000 stop_paise=20000") &&
              contains(all, "leg=SHORT_PE entry_paise=9000 stop_paise=18000") &&
              contains(all, "event=TIME_EXIT") && contains(all, "summary outcome=PASS"),
          "pass: stops from the average fill price; time exit reported");
    check(!contains(all, "event=STOP_LOSS"), "pass: no stop hit");
    check_no_secrets(env, "pass");
    // The token header is on every order request.
    bool headers = true;
    for (const HttpRequest& r : env.venue.requests) {
        if (r.operation == "condor_session") {
            continue;
        }
        bool found = false;
        for (const HttpHeader& h : r.headers) {
            found = found || h.name == "X-Synth-Auth";
        }
        headers = headers && found;
    }
    check(headers, "pass: token header on every order and book request");
}

void test_stop_loss_one_side()
{
    FakeEnvironment env;
    env.start_minute = 14 * 60;  // Long enough to see the stop before the exit.
    // Once the entry exists, the CE short trades at its stop (100.00 x 2.0).
    const int code = run_hooked(env, [](FakeEnvironment& e) {
        if (e.venue.orders.size() >= 4) {
            e.ltps[601] = 20000;
            e.venue.price[ins_short_ce] = 20000;
        }
    });
    const std::string all = env.all_output();
    check(code == condor_exit_pass, "stop: run ends flat, exit 0");
    check(contains(all, "event=STOP_LOSS leg=SHORT_CE ltp_paise=20000 stop_paise=20000"),
          "stop: CE stop at LTP >= fill x 2.0");
    check(!contains(all, "event=STOP_LOSS leg=SHORT_PE"), "stop: PE untouched by the CE stop");
    // CE side closed first (orders 4 and 5); PE closed only at the time exit.
    check(env.venue.orders.size() == 8 && env.venue.orders[4].ins == ins_short_ce &&
              env.venue.orders[4].buy && env.venue.orders[5].ins == ins_hedge_ce &&
              !env.venue.orders[5].buy && env.venue.orders[6].ins == ins_short_pe,
          "stop: CE short bought back, then CE hedge sold; PE side later");
    check(env.venue.orders[4].limit == 20300,
          "stop: first buy-back limit min(LTP + 3.00, fill x 2.2) = 203.00");
    check(contains(all, "event=TIME_EXIT"), "stop: PE side closed at the time exit");
}

void test_chase()
{
    FakeEnvironment env;
    // Entry fills; then the CE short trades at 204.00 on the venue while the
    // snapshot shows 200.00: the first buy-back (203.00) misses, the second
    // (205.00) fills.
    env.start_minute = 14 * 60;
    const int code = run_hooked(env, [](FakeEnvironment& e) {
        if (e.venue.orders.size() >= 4) {
            e.ltps[601] = 20000;
            e.venue.price[ins_short_ce] = 20400;
        }
    });
    check(code == condor_exit_pass, "chase: exit 0");
    check(env.venue.orders.size() >= 6 && env.venue.orders[4].limit == 20300 &&
              env.venue.orders[4].state == "S_CXL" && env.venue.orders[5].limit == 20500 &&
              env.venue.orders[5].state == "S_FILL" && env.venue.orders[5].qty == 130,
          "chase: first limit cancelled unfilled, re-placed at LTP + 5.00 and filled");
    check(env.venue.net(ins_short_ce) == 0 && env.venue.net(ins_hedge_ce) == 0,
          "chase: CE side flat");
}

void test_hedge_not_filled()
{
    FakeEnvironment env;
    env.venue.never_fill.insert(ins_hedge_pe);
    const int code = run_cli(env, live_args());
    check(code == condor_exit_manual_action, "hedge unfilled: exit 4 (unwound, operator checks)");
    check(env.venue.orders.size() == 3 && env.venue.orders[1].state == "S_CXL" &&
              env.venue.orders[2].ins == ins_hedge_ce && !env.venue.orders[2].buy,
          "hedge unfilled: PE hedge cancelled; filled CE hedge sold; no short placed");
    check(env.venue.net(ins_hedge_ce) == 0 && env.venue.net(ins_hedge_pe) == 0,
          "hedge unfilled: flat");
    check(read_condor_state_phase(env.state()) == std::string{"MANUAL"},
          "hedge unfilled: state MANUAL blocks a restart until checked");
}

void test_nothing_filled()
{
    FakeEnvironment env;
    env.venue.never_fill = {ins_hedge_ce, ins_hedge_pe};
    const int code = run_cli(env, live_args());
    check(code == condor_exit_failed && env.venue.orders.size() == 2 &&
              env.venue.orders[0].state == "S_CXL" && env.venue.orders[1].state == "S_CXL",
          "nothing filled: both hedges cancelled, exit 1");
    check(read_condor_state_phase(env.state()) == std::string{"FLAT"},
          "nothing filled: state FLAT");
}

void test_short_not_filled()
{
    FakeEnvironment env;
    env.venue.never_fill.insert(ins_short_pe);
    const int code = run_cli(env, live_args());
    check(code == condor_exit_manual_action, "short unfilled: exit 4");
    check(env.venue.net(ins_short_ce) == 0 && env.venue.net(ins_short_pe) == 0 &&
              env.venue.net(ins_hedge_ce) == 0 && env.venue.net(ins_hedge_pe) == 0,
          "short unfilled: everything unwound (short bought back, hedges sold)");
    // Unwind order: CE short bought back before any hedge is sold.
    std::size_t short_back = 0;
    std::size_t first_hedge_sale = 0;
    for (std::size_t i = 0; i < env.venue.orders.size(); ++i) {
        const VenueOrder& o = env.venue.orders[i];
        if (o.ins == ins_short_ce && o.buy) {
            short_back = i;
        }
        if ((o.ins == ins_hedge_ce || o.ins == ins_hedge_pe) && !o.buy && first_hedge_sale == 0) {
            first_hedge_sale = i;
        }
    }
    check(short_back > 0 && first_hedge_sale > short_back,
          "short unfilled: short bought back before the hedges are sold");
}

// ---------------------------------------------------------------------------
// LIVE-TR-017: uncertain sends, failed book reads, short re-pricing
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

std::vector<std::string> place_tags(const FakeVenue& v)
{
    std::vector<std::string> tags;
    for (const HttpRequest& r : v.requests) {
        if (r.operation == "condor_place") {
            tags.push_back(member_text(r.body, "tg"));
        }
    }
    return tags;
}

void test_tr017_pure()
{
    check(condor_reprice_allowed(9900, 9600, 300) && condor_reprice_allowed(9900, 9950, 300) &&
              !condor_reprice_allowed(9900, 9595, 300) && condor_reprice_allowed(9900, 9900, 0) &&
              !condor_reprice_allowed(9900, 9895, 0),
          "tr017: re-price allowed while new limit + max slip >= first limit");
    MapConfigSource source;
    check(load_uncertain_resolve(source) == milliseconds{20000},
          "tr017: resolve window defaults to 20000 ms");
    source.set(std::string{key_uncertain_resolve_ms}, "5000");
    check(load_uncertain_resolve(source) == milliseconds{5000}, "tr017: resolve window 5000 accepted");
    source.set(std::string{key_uncertain_resolve_ms}, "60000");
    check(load_uncertain_resolve(source) == milliseconds{60000}, "tr017: resolve window 60000 accepted");
    for (const char* bad : {"4999", "60001", "abc", "", "-1", "100000"}) {
        source.set(std::string{key_uncertain_resolve_ms}, bad);
        check(!load_uncertain_resolve(source),
              std::string{"tr017: resolve window refused: "} + bad);
    }
}

void test_tr017_arguments()
{
    const auto parse = [](const std::vector<std::string>& args) {
        const std::vector<std::string_view> v{args.begin(), args.end()};
        return parse_condor_arguments(v);
    };
    {
        const auto r = parse(live_args());
        check(std::holds_alternative<CondorOptions>(r) &&
                  std::get<CondorOptions>(r).short_reprice_tries == 3 &&
                  std::get<CondorOptions>(r).short_max_slip_paise == 300,
              "tr017 args: defaults 3 re-prices, Rs 3.00 max slip");
    }
    {
        std::vector<std::string> a = live_args();
        a.emplace_back("--short-reprice-tries=0");
        a.emplace_back("--short-max-slip=12.5");
        const auto r = parse(a);
        check(std::holds_alternative<CondorOptions>(r) &&
                  std::get<CondorOptions>(r).short_reprice_tries == 0 &&
                  std::get<CondorOptions>(r).short_max_slip_paise == 1250,
              "tr017 args: --short-reprice-tries=0 --short-max-slip=12.5 accepted");
    }
    const std::pair<std::string, std::string_view> bad[] = {
        {"--short-reprice-tries=6", flag_short_reprice_tries},
        {"--short-reprice-tries=-1", flag_short_reprice_tries},
        {"--short-reprice-tries=", flag_short_reprice_tries},
        {"--short-max-slip=20.01", flag_short_max_slip},
        {"--short-max-slip=abc", flag_short_max_slip},
    };
    for (const auto& [arg, flag] : bad) {
        std::vector<std::string> a = live_args();
        a.push_back(arg);
        const auto r = parse(a);
        const auto* f = std::get_if<DrillArgFailure>(&r);
        check(f && f->kind == DrillArgError::INVALID_VALUE && f->flag == flag,
              "tr017 args: refused " + arg);
    }
    {
        FakeEnvironment env;
        env.config.set(std::string{key_uncertain_resolve_ms}, "1000");
        check(run_cli(env, live_args()) == condor_exit_setup_failed && env.venue.requests.empty() &&
                  env.credential_reads == 0 &&
                  contains(env.all_output(), "key=LT_STRATEGY_UNCERTAIN_RESOLVE_MS"),
              "tr017 config: resolve window out of range refused before any request");
    }
}

// (i) The send times out but the order reached the venue: found by its tag.
void test_uncertain_found_in_book()
{
    FakeEnvironment env;
    env.venue.unknown_place_for = ins_short_ce;
    env.venue.unknown_place_records = true;
    const int code = run_cli(env, live_args());
    const std::string all = env.all_output();
    check(code == condor_exit_pass && env.venue.orders.size() == 8 && all_flat(env) &&
              read_condor_state_phase(env.state()) == std::string{"FLAT"},
          "uncertain found: the run continues to the time exit, flat, exit 0");
    check(contains(all, "event=UNCERTAIN_RESOLVED result=FOUND leg=SHORT_CE side=SELL "
                        "state=FILLED filled=130") &&
              contains(all, "leg=SHORT_CE entry_paise=10000 stop_paise=20000") &&
              !contains(all, "MANUAL_ACTION_REQUIRED") && !contains(all, "event=REPRICE"),
          "uncertain found: resolved FOUND, entry from the book, no MANUAL, no re-place");
    check_no_secrets(env, "uncertain found");
}

// (ii) The send times out and the order never reached the venue.
void test_uncertain_absent_replaced()
{
    {
        FakeEnvironment env;
        env.venue.unknown_place_for = ins_short_ce;
        const int code = run_cli(env, live_args());
        const std::string all = env.all_output();
        const std::vector<std::string> tags = place_tags(env.venue);
        check(code == condor_exit_pass && all_flat(env) &&
                  read_condor_state_phase(env.state()) == std::string{"FLAT"},
              "uncertain absent: treated as not placed; run continues, flat, exit 0");
        check(contains(all, "event=UNCERTAIN_RESOLVE leg=SHORT_CE side=SELL window_ms=20000") &&
                  contains(all, "event=UNCERTAIN_RESOLVED result=ABSENT leg=SHORT_CE side=SELL "
                                "state=ABSENT filled=0 good_reads=") &&
                  contains(all, "event=ORDER leg=SHORT_CE side=SELL state=NOT_PLACED filled=0") &&
                  contains(all, "event=REPRICE leg=SHORT_CE attempt=1 qty=130 limit_paise=9900"),
              "uncertain absent: resolve logged, ABSENT after the window, re-placed");
        check(env.venue.orders.size() == 8 && env.venue.orders[3].ins == ins_short_ce &&
                  !env.venue.orders[3].buy && env.venue.orders[3].state == "S_FILL" &&
                  tags.size() == 9 && std::set<std::string>(tags.begin(), tags.end()).size() == 9,
              "uncertain absent: one new SELL with a fresh tag (9 sends, 9 distinct tags)");
        check_no_secrets(env, "uncertain absent");
    }
    {
        FakeEnvironment env;
        env.venue.unknown_place_for = ins_short_ce;
        env.config.set(std::string{key_uncertain_resolve_ms}, "5000");
        std::vector<std::string> a = live_args();
        a.emplace_back("--short-reprice-tries=0");
        const int code = run_cli(env, a);
        const std::string all = env.all_output();
        check(code == condor_exit_manual_action && all_flat(env) &&
                  contains(all, "window_ms=5000") &&
                  contains(all, "event=UNCERTAIN_RESOLVED result=ABSENT leg=SHORT_CE") &&
                  contains(all, "step=SHORTS result=FAIL error=NOT_FILLED") &&
                  !contains(all, "error=ORDER_UNCERTAIN") &&
                  count_orders(env.venue, ins_short_ce, false) == 0,
              "uncertain absent, no re-price: certain not-filled -> unwound as before (exit 4, flat)");
    }
}

// (iii) The send times out and the book cannot be read: MANUAL as before.
void test_uncertain_book_unreadable()
{
    FakeEnvironment env;
    env.venue.unknown_place_for = ins_short_ce;
    env.venue.book_down_on_unknown = true;
    const int code = run_cli(env, live_args());
    const std::string all = env.all_output();
    check(code == condor_exit_manual_action && env.venue.orders.size() == 3 &&
              read_condor_state_phase(env.state()) == std::string{"MANUAL"},
          "uncertain unreadable: exit 4, nothing more sent, state MANUAL");
    check(contains(all, "event=UNCERTAIN_RESOLVED result=UNREADABLE leg=SHORT_CE side=SELL "
                        "good_reads=0") &&
              contains(all, "event=BOOK_READ result=FAIL") &&
              contains(all, "step=SHORTS result=FAIL error=ORDER_UNCERTAIN") &&
              contains(all, "MANUAL_ACTION_REQUIRED"),
          "uncertain unreadable: UNREADABLE logged, ORDER_UNCERTAIN, operator notice");
}

// (iv) One failed book read mid-window changes nothing.
void test_book_read_fails_once()
{
    FakeEnvironment env;
    env.venue.fail_book_when_orders = 4;  // The first read after the shorts are placed.
    env.venue.fail_book_count = 1;
    const int code = run_cli(env, live_args());
    const std::string all = env.all_output();
    check(code == condor_exit_pass && env.venue.orders.size() == 8 && all_flat(env) &&
              env.venue.failed_book_reads == 1,
          "book read fails once: run unchanged, exit 0, flat");
    check(contains(all, "event=BOOK_READ result=FAIL") && !contains(all, "certain=NO") &&
              !contains(all, "event=CANCEL") && !contains(all, "event=REPRICE") &&
              env.venue.orders[2].state == "S_FILL" && env.venue.orders[3].state == "S_FILL",
          "book read fails once: logged; no cancel, no re-price, no uncertain order");
}

// The read at the fill window's end fails: read again before deciding.
void test_book_read_fails_at_deadline()
{
    FakeEnvironment env;
    env.venue.fail_book_when_orders = 4;
    env.venue.fail_book_count = 7;  // Reads 1..6 of the window and the first retry.
    const int code = run_cli(env, live_args());
    const std::string all = env.all_output();
    check(code == condor_exit_pass && env.venue.orders.size() == 8 && all_flat(env) &&
              env.venue.failed_book_reads == 7 && env.venue.orders[2].state == "S_FILL" &&
              env.venue.orders[3].state == "S_FILL" && !contains(all, "event=CANCEL") &&
              !contains(all, "event=REPRICE"),
          "book read fails at the window's end: re-read, fills seen, nothing cancelled");
}

// (v) A short not filled in the window is re-priced and fills on the 2nd try.
void test_reprice_second_try()
{
    FakeEnvironment env;
    env.venue.price[ins_short_ce] = 9850;  // Below the first limit (99.00): no fill.
    const int code = run_hooked(env, [](FakeEnvironment& e) {
        if (e.venue.orders.size() >= 4) {
            e.ltps[601] = 9850;
        }
    });
    const std::string all = env.all_output();
    check(code == condor_exit_pass && all_flat(env) &&
              read_condor_state_phase(env.state()) == std::string{"FLAT"},
          "re-price: run completes, flat, exit 0");
    check(env.venue.orders.size() == 9 && env.venue.orders[2].ins == ins_short_ce &&
              env.venue.orders[2].limit == 9900 && env.venue.orders[2].state == "S_CXL" &&
              env.venue.orders[2].filled == 0 && env.venue.orders[4].ins == ins_short_ce &&
              !env.venue.orders[4].buy && env.venue.orders[4].limit == 9750 &&
              env.venue.orders[4].qty == 130 && env.venue.orders[4].state == "S_FILL",
          "re-price: first SELL cancelled unfilled; re-placed at LTP - 1.00 = 97.50 and filled");
    check(contains(all, "event=REPRICE leg=SHORT_CE attempt=1 qty=130 limit_paise=9750 "
                        "first_limit_paise=9900") &&
              !contains(all, "result=STOP") &&
              contains(all, "leg=SHORT_CE entry_paise=9850 stop_paise=19700"),
          "re-price: logged; entry and stop from the re-priced fill");
}

// (vi) The re-priced limit would fall beyond the max slip: unwind as before.
void test_reprice_beyond_slip()
{
    {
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
                  read_condor_state_phase(env.state()) == std::string{"MANUAL"},
              "re-price beyond slip: no second SELL; everything unwound; exit 4");
        check(contains(all, "event=REPRICE leg=SHORT_CE attempt=1 qty=130 limit_paise=8900 "
                            "first_limit_paise=9900 result=STOP error=BEYOND_MAX_SLIP") &&
                  contains(all, "step=SHORTS result=FAIL error=NOT_FILLED"),
              "re-price beyond slip: STOP logged, NOT_FILLED");
    }
    {
        FakeEnvironment env;
        env.venue.price[ins_short_ce] = 9000;
        HookedEnvironment hooked{env, [](FakeEnvironment& e) {
                                     if (e.venue.orders.size() >= 4) {
                                         e.ltps[601] = 9000;
                                     }
                                 }};
        std::vector<std::string> args = live_args();
        args.emplace_back("--short-max-slip=12.00");
        const std::vector<std::string_view> views{args.begin(), args.end()};
        const int code = run_condor_cli(views, hooked);
        check(code == condor_exit_pass && all_flat(env) &&
                  contains(env.all_output(), "leg=SHORT_CE entry_paise=9000 stop_paise=18000"),
              "re-price: --short-max-slip=12.00 allows the 89.00 limit; filled at 90.00");
    }
}

// (vii) A partial fill, then the remainder re-priced; quantity and average kept.
void test_reprice_partial_fill()
{
    FakeEnvironment env;
    env.venue.partial_fill[ins_short_ce] = 65;
    const int code = run_hooked(env, [](FakeEnvironment& e) {
        if (e.venue.orders.size() >= 4) {
            e.ltps[601] = 9800;
            e.venue.price[ins_short_ce] = 9800;
        }
    });
    const std::string all = env.all_output();
    check(code == condor_exit_pass && all_flat(env), "partial: run completes, flat, exit 0");
    check(env.venue.orders.size() == 9 && env.venue.orders[2].filled == 65 &&
              env.venue.orders[2].state == "S_CXL" && env.venue.orders[4].ins == ins_short_ce &&
              env.venue.orders[4].qty == 65 && env.venue.orders[4].limit == 9700 &&
              env.venue.orders[4].filled == 65,
          "partial: 65 filled and the rest cancelled; remainder 65 re-placed at 97.00");
    // (65 x 100.00 + 65 x 98.00) / 130 = 99.00; stop 198.00.
    check(contains(all, "event=REPRICE leg=SHORT_CE attempt=1 qty=65 limit_paise=9700") &&
              contains(all, "leg=SHORT_CE entry_paise=9900 stop_paise=19800"),
          "partial: entry = quantity-weighted average, stop from it");
    bool buyback = false;
    for (const VenueOrder& o : env.venue.orders) {
        buyback = buyback || (o.ins == ins_short_ce && o.buy && o.qty == 130 && o.filled == 130);
    }
    check(buyback, "partial: the exit buys back the whole 130");
}

void test_short_reprice_counts()
{
    {
        FakeEnvironment env;
        env.venue.never_fill.insert(ins_short_pe);
        const int code = run_cli(env, live_args());
        const std::string all = env.all_output();
        bool cancelled = true;
        for (const VenueOrder& o : env.venue.orders) {
            if (o.ins == ins_short_pe && !o.buy) {
                cancelled = cancelled && o.state == "S_CXL" && o.filled == 0;
            }
        }
        check(code == condor_exit_manual_action && all_flat(env) &&
                  count_orders(env.venue, ins_short_pe, false) == 4 && cancelled &&
                  contains(all, "event=REPRICE leg=SHORT_PE attempt=3") &&
                  !contains(all, "attempt=4"),
              "re-price: never filled -> 1 + 3 SELLs, each cancelled, then unwound (exit 4)");
    }
    {
        FakeEnvironment env;
        env.venue.never_fill.insert(ins_short_pe);
        std::vector<std::string> a = live_args();
        a.emplace_back("--short-reprice-tries=0");
        const int code = run_cli(env, a);
        check(code == condor_exit_manual_action && all_flat(env) &&
                  count_orders(env.venue, ins_short_pe, false) == 1 &&
                  !contains(env.all_output(), "event=REPRICE"),
              "re-price: --short-reprice-tries=0 keeps the old immediate unwind");
    }
}

void test_stale_feed()
{
    FakeEnvironment env;
    env.start_minute = 14 * 60;
    const int code = run_hooked(env, [](FakeEnvironment& e) {
        if (e.venue.orders.size() >= 4 && !e.frozen_at_ns) {
            e.frozen_at_ns = e.utc_now_ns();  // The recorder stops writing.
        }
    });
    const std::string all = env.all_output();
    check(code == condor_exit_pass && contains(all, "event=FEED_STALE") &&
              !contains(all, "event=TIME_EXIT"),
          "stale: every side squared off on a stale snapshot");
    check(env.venue.net(ins_short_ce) == 0 && env.venue.net(ins_short_pe) == 0 &&
              env.venue.net(ins_hedge_ce) == 0 && env.venue.net(ins_hedge_pe) == 0,
          "stale: flat");
}

void test_stale_alert_only()
{
    FakeEnvironment env;
    env.start_minute = 14 * 60;
    env.config.set("LT_STALE_ACTION", "ALERT");
    const int code = run_hooked(env, [](FakeEnvironment& e) {
        if (e.venue.orders.size() >= 4 && !e.frozen_at_ns) {
            e.frozen_at_ns = e.utc_now_ns();  // The recorder stops writing.
        }
    });
    const std::string all = env.all_output();
    check(code == condor_exit_pass && contains(all, "condor event=FEED_STALE action=ALERT_ONLY") &&
              contains(all, "event=TIME_EXIT"),
          "stale alert: logged once, the run keeps holding until the time exit");
    check(all.find("event=FEED_STALE") == all.rfind("event=FEED_STALE"),
          "stale alert: one alert line, no square-off on staleness");
}

void test_stale_backup_feed()
{
    FakeEnvironment env;
    env.start_minute = 14 * 60;
    env.config.set("LT_LTP_BACKUP_FILE", "syn/ltp_backup.json");
    env.backup_live = true;
    const int code = run_hooked(env, [](FakeEnvironment& e) {
        if (e.venue.orders.size() >= 4 && !e.frozen_at_ns) {
            e.frozen_at_ns = e.utc_now_ns();  // The recorder stops writing.
        }
    });
    const std::string all = env.all_output();
    check(code == condor_exit_pass && contains(all, "condor event=FEED_BACKUP") &&
              !contains(all, "event=FEED_STALE") && contains(all, "event=TIME_EXIT"),
          "backup feed: quotes switch to the backup file, no stale event");
}

void test_stale_action_invalid()
{
    FakeEnvironment env;
    env.config.set("LT_STALE_ACTION", "MAYBE");
    const int code = run_cli(env, live_args());
    check(code == condor_exit_setup_failed && env.venue.orders.empty(),
          "stale action: an unknown value is refused before any order");
}

void test_operator_exit_key()
{
    FakeEnvironment env;
    env.start_minute = 14 * 60;
    env.exit_after_orders = 4;
    const int code = run_cli(env, live_args());
    const std::string all = env.all_output();
    check(code == condor_exit_pass && contains(all, "condor event=OPERATOR_EXIT") &&
              !contains(all, "event=TIME_EXIT") &&
              env.venue.net(ins_short_ce) == 0 && env.venue.net(ins_short_pe) == 0 &&
              env.venue.net(ins_hedge_ce) == 0 && env.venue.net(ins_hedge_pe) == 0,
          "operator exit: x squares off this run and ends flat");
}

void test_refusals()
{
    {
        FakeEnvironment env;
        env.files["syn/state.json"] = R"({"phase":"OPEN","legs":[]})";
        const int code = run_cli(env, live_args());
        check(code == condor_exit_refused && env.credential_reads == 0 && env.transports == 0 &&
                  contains(env.all_output(), "state_error=OPEN_STATE_FOUND"),
              "refusal: a state file not FLAT blocks a new start");
    }
    {
        FakeEnvironment env;
        env.files["syn/state.json"] = R"({"phase":"FLAT","legs":[]})";
        env.venue.never_fill = {ins_hedge_ce, ins_hedge_pe};
        check(run_cli(env, live_args()) == condor_exit_failed,
              "refusal: a FLAT state file allows a start");
    }
    {
        FakeEnvironment env;
        std::vector<std::string> a = live_args();
        a.erase(std::find(a.begin(), a.end(), "--execute-condor"));
        check(run_cli(env, a) == condor_exit_refused && env.credential_reads == 0 &&
                  env.transports == 0,
              "refusal: guard refused before any credential or transport");
    }
    {
        FakeEnvironment env;
        env.frozen_at_ns = base_utc_ns - 120ULL * 1000000000ULL;
        check(run_cli(env, live_args()) == condor_exit_setup_failed && env.credential_reads == 0 &&
                  contains(env.all_output(), "quote_error=SNAPSHOT_STALE"),
              "refusal: stale snapshot before entry; no credential read");
    }
    {
        FakeEnvironment env;
        env.ltps.erase(602);
        check(run_cli(env, live_args()) == condor_exit_setup_failed &&
                  contains(env.all_output(), "quote_error=SHORT_QUOTE_MISSING"),
              "refusal: a short without a quote");
    }
    {
        FakeEnvironment env;
        env.files["syn/xts.csv"] = "ID,SYM,KIND,EXP,STRIKE,OT,LOT,TICK\n"
                                   "9601,UNDX,OPTX,2026-10-13,25000,C,65,0.05\n"
                                   "9602,UNDX,OPTX,2026-10-13,25000,P,65,0.05\n"
                                   "9603,UNDX,OPTX,2026-10-13,26000,C,65,0.05\n";
        check(run_cli(env, live_args()) == condor_exit_setup_failed &&
                  contains(env.all_output(), "instrument_error=NOT_FOUND leg=HEDGE_PE"),
              "refusal: a hedge missing from a master");
    }
    {
        FakeEnvironment env;
        env.config.set(std::string{key_condor_book_price_field}, "bad name");
        check(run_cli(env, live_args()) == condor_exit_setup_failed && env.credential_reads == 0 &&
                  contains(env.all_output(), "key=LT_CONDOR_BOOK_PRICE_FIELD"),
              "refusal: invalid price field key before any credential");
    }
    for (const std::uint32_t minute : {9U * 60U + 10U, 15U * 60U + 0U}) {
        FakeEnvironment env;
        env.start_minute = minute;
        check(run_cli(env, live_args()) == condor_exit_refused && env.credential_reads == 0 &&
                  contains(env.all_output(), "window_error=OUTSIDE_ENTRY_WINDOW"),
              "refusal: no entry before 09:15 or from the exit time on");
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
        env.config.set("LT_KILL_SWITCH_FILE", "syn/kill.json");
        env.files["syn/kill.json"] = R"({"date":"2026-10-07","reason":"MTM_CAP"})";
        check(run_cli(env, live_args()) == condor_exit_refused && env.credential_reads == 0 &&
                  env.venue.requests.empty() && contains(env.all_output(), "KILL_SWITCH_ACTIVE"),
              "kill switch: active today -> no entry, no credential, no request");
    }
    {
        FakeEnvironment env;
        env.config.set("LT_KILL_SWITCH_FILE", "syn/kill.json");
        env.files["syn/kill.json"] = R"({"date":"2026-10-06","reason":"MANUAL"})";
        env.venue.never_fill = {ins_hedge_ce, ins_hedge_pe};
        check(run_cli(env, live_args()) != condor_exit_refused,
              "kill switch: yesterday's file does not block today");
    }
    {
        FakeEnvironment env;
        env.start_minute = 14 * 60;
        env.config.set("LT_KILL_SWITCH_FILE", "syn/kill.json");
        const int code = run_hooked(env, [](FakeEnvironment& e) {
            if (e.venue.orders.size() >= 4 && e.files.count("syn/kill.json") == 0) {
                e.files["syn/kill.json"] = R"({"date":"2026-10-07","reason":"MTM_CAP"})";
            }
        });
        const std::string all = env.all_output();
        check(code == condor_exit_pass && contains(all, "condor event=KILL_SWITCH") &&
                  !contains(all, "event=TIME_EXIT") && env.venue.net(ins_short_ce) == 0 && env.venue.net(ins_short_pe) == 0 &&
                  env.venue.net(ins_hedge_ce) == 0 && env.venue.net(ins_hedge_pe) == 0,
              "kill switch: trips mid-run -> every leg squared off, flat, exit 0");
    }
}

// LIVE-TR-018: this run's own kill file (the P&L page Exit button).
void test_run_kill_file()
{
    {
        FakeEnvironment env;
        env.config.set("LT_RUN_KILL_FILE", "syn/run_kill.json");
        env.files["syn/run_kill.json"] = R"({"date":"2026-10-07","reason":"OWNER_PAGE_EXIT"})";
        check(run_cli(env, live_args()) == condor_exit_refused && env.credential_reads == 0 &&
                  env.venue.requests.empty() && contains(env.all_output(), "RUN_KILL_ACTIVE"),
              "run kill: active today at start -> refused, no credential, no request");
    }
    {
        FakeEnvironment env;
        env.config.set("LT_RUN_KILL_FILE", "syn/run_kill.json");
        env.files["syn/run_kill.json"] = R"({"date":"2026-10-06","reason":"OWNER_PAGE_EXIT"})";
        env.venue.never_fill = {ins_hedge_ce, ins_hedge_pe};
        check(run_cli(env, live_args()) != condor_exit_refused,
              "run kill: yesterday's file does not block today");
    }
    {
        FakeEnvironment env;
        env.start_minute = 14 * 60;
        env.config.set("LT_KILL_SWITCH_FILE", "syn/kill.json");
        env.config.set("LT_RUN_KILL_FILE", "syn/run_kill.json");
        const int code = run_hooked(env, [](FakeEnvironment& e) {
            if (e.venue.orders.size() >= 4 && e.files.count("syn/run_kill.json") == 0) {
                e.files["syn/run_kill.json"] = R"({"date":"2026-10-07","reason":"OWNER_PAGE_EXIT"})";
            }
        });
        const std::string all = env.all_output();
        check(code == condor_exit_pass && contains(all, "condor event=RUN_KILL") &&
                  !contains(all, "event=KILL_SWITCH") && !contains(all, "event=TIME_EXIT") &&
                  env.venue.net(ins_short_ce) == 0 && env.venue.net(ins_short_pe) == 0 &&
                  env.venue.net(ins_hedge_ce) == 0 && env.venue.net(ins_hedge_pe) == 0,
              "run kill: trips mid-run -> every leg (shorts and hedges) squared off, flat, exit 0");
    }
    {
        // The CE side stops out first; the Exit button then closes what is left (PE short + PE hedge).
        FakeEnvironment env;
        env.start_minute = 14 * 60;
        env.config.set("LT_RUN_KILL_FILE", "syn/run_kill.json");
        const int code = run_hooked(env, [](FakeEnvironment& e) {
            if (e.venue.orders.size() >= 4) {
                e.ltps[601] = 20000;
                e.venue.price[ins_short_ce] = 20000;
            }
            if (e.venue.orders.size() >= 6 && e.files.count("syn/run_kill.json") == 0) {
                e.files["syn/run_kill.json"] = R"({"date":"2026-10-07","reason":"OWNER_PAGE_EXIT"})";
            }
        });
        const std::string all = env.all_output();
        check(code == condor_exit_pass && contains(all, "event=STOP_LOSS leg=SHORT_CE") &&
                  contains(all, "condor event=RUN_KILL") && !contains(all, "event=TIME_EXIT") &&
                  env.venue.orders.size() == 8 && env.venue.orders[6].ins == ins_short_pe &&
                  env.venue.orders[6].buy && env.venue.net(ins_short_pe) == 0 && env.venue.net(ins_hedge_pe) == 0 &&
                  env.venue.net(ins_short_ce) == 0 && env.venue.net(ins_hedge_ce) == 0,
              "run kill after a one-side stop: the remaining PE short and hedge are squared off, flat");
    }
    {
        FakeEnvironment env;
        env.config.set("LT_RUN_KILL_FILE", std::string{"bad"} + '\x01' + "path");
        check(run_cli(env, live_args()) == condor_exit_setup_failed && env.venue.requests.empty() &&
                  contains(env.all_output(), "key=LT_RUN_KILL_FILE"),
              "run kill: an invalid path is refused before any request");
    }
}


void test_atm_by_prices()
{
    {
        const AtmCandidate c[] = {{2495000, 12000, 7000}, {2500000, 10000, 9000}, {2505000, 9600, 9550},
                                  {2510000, 8000, std::nullopt}};
        const AtmChoice a = choose_atm_strike(2500000, c);
        check(a.from_prices && a.strike_paise == 2505000 && a.synthetic_future_paise == std::int64_t{2505050},
              "atm: the strike with the smallest |CE - PE| wins; synthetic = strike + CE - PE");
        const AtmCandidate tie[] = {{2495000, 9000, 9100}, {2505000, 9000, 8900}};
        check(choose_atm_strike(2500000, tie).strike_paise == 2495000,
              "atm: a tie goes to the strike nearer the spot ATM, then the lower");
        const AtmCandidate none[] = {{2500000, 10000, std::nullopt}};
        const AtmChoice f = choose_atm_strike(2500000, none);
        check(!f.from_prices && f.strike_paise == 2500000 && !f.synthetic_future_paise,
              "atm: no fully quoted strike -> spot-rounded ATM");
    }
    {
        // Spot 25012.40 rounds to 25000, but 25050 has the smaller CE - PE gap.
        FakeEnvironment env;
        env.files["syn/dhan.csv"] += "607,UNDX,OPTX,2026-10-13,25050,C,65,0.05\n"
                                     "608,UNDX,OPTX,2026-10-13,25050,P,65,0.05\n";
        env.files["syn/xts.csv"] += "9607,UNDX,OPTX,2026-10-13,25050,C,65,0.05\n"
                                    "9608,UNDX,OPTX,2026-10-13,25050,P,65,0.05\n";
        env.ltps[607] = 9600;
        env.ltps[608] = 9550;
        std::vector<std::string> a = common_args();
        a.emplace_back("--dry-run");
        a.emplace_back("--hedge-ce-strike=26000");
        a.emplace_back("--hedge-pe-strike=24000");
        const int code = run_cli(env, a);
        const std::string all = env.all_output();
        check(code == condor_exit_pass &&
                  contains(all, "atm_paise=2505000 atm_method=MIN_CE_PE_GAP spot_atm_paise=2500000 "
                                "synthetic_future_paise=2505050") &&
                  contains(all, "leg=SHORT_CE strike_paise=2505000") &&
                  contains(all, "leg=SHORT_PE strike_paise=2505000"),
              "atm: the plan uses the price-based ATM for both shorts and prints how it was chosen");
    }
}

}  // namespace

int main()
{
    test_pricing();
    test_files();
    test_arguments();
    test_dry_run();
    test_pass_time_exit();
    test_pass_lite_lots();
    test_stop_loss_one_side();
    test_chase();
    test_hedge_not_filled();
    test_nothing_filled();
    test_short_not_filled();
    test_tr017_pure();
    test_tr017_arguments();
    test_uncertain_found_in_book();
    test_uncertain_absent_replaced();
    test_uncertain_book_unreadable();
    test_book_read_fails_once();
    test_book_read_fails_at_deadline();
    test_reprice_second_try();
    test_reprice_beyond_slip();
    test_reprice_partial_fill();
    test_short_reprice_counts();
    test_stale_feed();
    test_stale_alert_only();
    test_stale_backup_feed();
    test_stale_action_invalid();
    test_operator_exit_key();
    test_refusals();
    test_kill_switch();
    test_run_kill_file();
    test_atm_by_prices();
    return lt_test::finish("test_iron_condor");
}
