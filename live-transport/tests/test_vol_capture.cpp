// Strategy 4 (CALL) / Strategy 5 (PUT) single-sided vol capture at its
// offline boundaries: OTM+1 strike, +30-point stop, chase, arguments,
// product-type check, dry-run plan, full runs against an in-memory venue on a
// fake clock (RMS order, stop, operator exit, time exit, unwind, uncertain
// orders), and refusals. Fixtures follow test_iron_condor.cpp.
// No socket is opened. Hosts are RFC 2606 reserved names; every credential,
// name, id, and value is synthetic.

#include "test_support.hpp"

#include <live_transport/vol_capture.hpp>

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
            if (request.operation == "capture_session") {
                return HttpResponse{session_status, {}, std::string{session_ok}};
            }
            if (request.operation == "capture_place") {
                return place(request);
            }
            if (request.operation == "capture_cancel") {
                const std::size_t at = request.target.find("oid=");
                const std::uint64_t oid = std::stoull(request.target.substr(at + 4));
                for (VenueOrder& o : orders) {
                    if (o.oid == oid && o.state == "S_OPEN") {
                        o.state = "S_CXL";
                    }
                }
                return HttpResponse{200, {}, "{}"};
            }
            if (request.operation == "capture_book") {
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
std::vector<std::string> g_extra;  // Strategy 18/19 tests: --otm-steps=0 --sl-percent=50 --lots=2.

std::vector<std::string> live_args()
{
    std::vector<std::string> a = common_args();
    a.push_back(g_side);
    a.insert(a.end(), g_extra.begin(), g_extra.end());
    for (const std::string& s :
         {std::string{"--execute-capture"}, std::string{"--auth-id=GATE-SYN-089"},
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
    return run_capture_cli(views, env);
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
    return run_capture_cli(views, hooked);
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

// ---------------------------------------------------------------------------
// Pure functions and arguments
// ---------------------------------------------------------------------------

void test_pricing()
{
    check(capture_short_strike(2500000, CaptureSide::CALL, 2) == 2510000 &&
              capture_short_strike(2500000, CaptureSide::PUT, 2) == 2490000,
          "strikes: OTM+2 is ATM +-100");
    check(capture_short_strike(2500000, CaptureSide::CALL) == 2505000 &&
              capture_short_strike(2500000, CaptureSide::PUT) == 2495000,
          "pricing: OTM+1 = ATM + 50 (CALL), ATM - 50 (PUT)");
    check(capture_stop_paise(8000, 3000) == 11000 && capture_stop_paise(12345, 3000) == 15345,
          "pricing: stop = fill + 30 points");
    check(capture_buyback_limit(11000, 8000, 3000, 0, 5) == 11300 &&
              capture_buyback_limit(13000, 8000, 3000, 0, 5) == 11500 &&
              capture_buyback_limit(13000, 8000, 3000, 1, 5) == 13500,
          "pricing: buy-back min(LTP + 3, fill + 35), then LTP + 5");
    check(capture_short_strike(2500000, CaptureSide::CALL, 0) == 2500000 &&
              capture_short_strike(2500000, CaptureSide::PUT, 0) == 2500000,
          "strikes: --otm-steps=0 is the ATM strike (Strategies 18/19)");
    check(capture_sl_from_percent(10000, 50, 5) == 5000 &&
              capture_sl_from_percent(9905, 50, 5) == 4955 &&
              capture_sl_from_percent(4, 50, 5) == 5,
          "pricing: --sl-percent=50 is half the fill, rounded up to a tick, at least one tick");
}

std::variant<CaptureOptions, DrillArgFailure> parse(std::vector<std::string> a)
{
    const std::vector<std::string_view> v{a.begin(), a.end()};
    return parse_capture_arguments(v);
}

void test_arguments()
{
    {
        std::vector<std::string> a = common_args();
        a.emplace_back("--dry-run");
        const auto r = parse(a);
        check(std::holds_alternative<DrillArgFailure>(r) &&
                  std::get<DrillArgFailure>(r).flag == flag_side,
              "args: --side is required");
    }
    {
        const auto r = parse(live_args());
        check(std::holds_alternative<CaptureOptions>(r) &&
                  std::get<CaptureOptions>(r).lots == 1 &&
                  std::get<CaptureOptions>(r).sl_paise == 2000 &&
                  std::get<CaptureOptions>(r).product_type == "NRML" &&
                  std::get<CaptureOptions>(r).base.execute,
              "args: defaults 1 lot, 20 points, NRML; --execute-capture arms");
    }
    {
        std::vector<std::string> a = live_args();
        a.emplace_back("--lots=2");
        a.emplace_back("--sl-points=25.5");
        a.emplace_back("--product-type=NRML");
        const auto r = parse(a);
        check(std::holds_alternative<CaptureOptions>(r) &&
                  std::get<CaptureOptions>(r).lots == 2 &&
                  std::get<CaptureOptions>(r).sl_paise == 2550,
              "args: lots and stop points");
    }
    {
        std::vector<std::string> a = live_args();
        a.emplace_back("--otm-steps=0");
        a.emplace_back("--sl-percent=50");
        a.emplace_back("--lots=2");
        const auto r = parse(a);
        check(std::holds_alternative<CaptureOptions>(r) &&
                  std::get<CaptureOptions>(r).otm_steps == 0 &&
                  std::get<CaptureOptions>(r).sl_percent == 50 &&
                  std::get<CaptureOptions>(r).lots == 2,
              "args: ATM short (--otm-steps=0), stop 50% of the fill, 2 lots");
    }
    {
        std::vector<std::string> a = live_args();
        a.emplace_back("--sl-points=30");
        a.emplace_back("--sl-percent=50");
        const auto r = parse(a);
        check(std::holds_alternative<DrillArgFailure>(r) &&
                  std::get<DrillArgFailure>(r).flag == flag_sl_percent,
              "args: --sl-points and --sl-percent together refused");
    }
    for (const std::string bad :
         {std::string{"--product-type=MIS"}, std::string{"--lots=0"}, std::string{"--lots=6"},
          std::string{"--sl-points=4"}, std::string{"--side=BOTH"}, std::string{"--execute-condor"},
          std::string{"--otm-steps=6"}, std::string{"--sl-percent=9"}, std::string{"--sl-percent=201"},
          std::string{"--sl-percent=1.5"}}) {
        std::vector<std::string> a = live_args();
        a.push_back(bad);
        check(std::holds_alternative<DrillArgFailure>(parse(a)), "args: refused " + bad);
    }
}

// ---------------------------------------------------------------------------
// Runs
// ---------------------------------------------------------------------------

void test_dry_run(const std::string& side)
{
    g_side = side;
    const bool call = side == "--side=CALL";
    FakeEnvironment env;
    add_otm_strikes(env);
    std::vector<std::string> a = common_args();
    a.emplace_back("--dry-run");
    a.push_back(side);
    const int code = run_cli(env, a);
    const std::string all = env.all_output();
    check(code == condor_exit_pass && env.credential_reads == 0 && env.transports == 0 &&
              env.venue.requests.empty() && env.state().empty(),
          side + " dry run: exit 0, no credential, transport, request, or state");
    check(contains(all, call ? "strategy=4_CALL_VOL_CAPTURE side=CALL run=DRY_RUN"
                             : "strategy=5_PUT_VOL_CAPTURE side=PUT run=DRY_RUN") &&
              contains(all, "atm_paise=2500000 atm_method=MIN_CE_PE_GAP spot_atm_paise=2500000 "
                            "synthetic_future_paise=2501000 qty=65 lots=1 sl_points_paise=2000 "
                            "product=NRML product_in_orders=YES"),
          side + " dry run: ATM, 65 qty, 20-point stop, NRML in orders");
    check(call ? contains(all, "leg=HEDGE_CE strike_paise=2600000 qty=65 ltp_paise=NONE side=BUY") &&
                     contains(all, "leg=SHORT_CE strike_paise=2505000 qty=65 ltp_paise=8000 "
                                   "side=SELL limit_paise=7900 stop_if_filled_at_limit_paise=9900")
               : contains(all, "leg=HEDGE_PE strike_paise=2400000 qty=65 ltp_paise=NONE side=BUY") &&
                     contains(all, "leg=SHORT_PE strike_paise=2495000 qty=65 ltp_paise=7500 "
                                   "side=SELL limit_paise=7400 stop_if_filled_at_limit_paise=9400"),
          side + " dry run: OTM+1 short and hedge strikes, limits, stop");
    check(contains(all, "dry_run=COMPLETE orders=NONE short_quoted=YES snapshot_fresh=YES"),
          side + " dry run: complete");
    check_no_secrets(env, side + " dry run");
}

void test_pass_time_exit(const std::string& side)
{
    g_side = side;
    const bool call = side == "--side=CALL";
    const std::uint64_t hedge = call ? ins_hedge_ce : ins_hedge_pe;
    const std::uint64_t sold = call ? ins_otm_ce : ins_otm_pe;
    FakeEnvironment env;
    add_otm_strikes(env);
    const int code = run_cli(env, live_args());
    const std::vector<std::pair<std::uint64_t, bool>> expected{
        {hedge, true}, {sold, false}, {sold, true}, {hedge, false}};
    check(code == condor_exit_pass && order_sequence(env.venue) == expected,
          side + " pass: hedge BUY, short SELL; exit short first, then hedge");
    bool sizes = true;
    for (const VenueOrder& o : env.venue.orders) {
        sizes = sizes && o.qty == 65 && o.filled == 65;
    }
    check(sizes, side + " pass: every order 65 and fully filled");
    check(env.venue.net(hedge) == 0 && env.venue.net(sold) == 0 &&
              read_condor_state_phase(env.state()) == std::string{"FLAT"},
          side + " pass: flat, state FLAT");
    const std::string all = env.all_output();
    check(contains(all, call ? "leg=SHORT_CE qty=65 entry_paise=8000 stop_paise=10000"
                             : "leg=SHORT_PE qty=65 entry_paise=7500 stop_paise=9500") &&
              contains(all, "event=TIME_EXIT") && contains(all, "summary outcome=PASS"),
          side + " pass: stop = fill + 30; time exit");
    check_no_secrets(env, side + " pass");
}

void test_stop_loss()
{
    g_side = "--side=CALL";
    FakeEnvironment env;
    add_otm_strikes(env);
    env.start_minute = 14 * 60;
    const int code = run_hooked(env, [](FakeEnvironment& e) {
        if (e.venue.orders.size() >= 2) {
            e.ltps[605] = 10000;
            e.venue.price[ins_otm_ce] = 10000;
        }
    });
    const std::string all = env.all_output();
    check(code == condor_exit_pass &&
              contains(all, "event=STOP_LOSS leg=SHORT_CE ltp_paise=10000 stop_paise=10000") &&
              !contains(all, "event=TIME_EXIT"),
          "stop: LTP at fill + 20 squares off at once");
    check(env.venue.orders.size() == 4 && env.venue.orders[2].ins == ins_otm_ce &&
              env.venue.orders[2].buy && env.venue.orders[2].limit == 10300 &&
              env.venue.orders[3].ins == ins_hedge_ce && !env.venue.orders[3].buy,
          "stop: short bought back at min(LTP + 3, fill + 25), then hedge sold");
    check(contains(all, "summary outcome=PASS realised_paise=" + std::to_string(-2000 * 65)),
          "stop: realised loss reported (20 points x 65)");
}

void test_operator_exit()
{
    g_side = "--side=PUT";
    FakeEnvironment env;
    add_otm_strikes(env);
    env.start_minute = 14 * 60;
    env.exit_after_orders = 2;
    const int code = run_cli(env, live_args());
    const std::string all = env.all_output();
    check(code == condor_exit_pass && contains(all, "event=OPERATOR_EXIT") &&
              !contains(all, "event=TIME_EXIT") && env.venue.net(ins_otm_pe) == 0 &&
              env.venue.net(ins_hedge_pe) == 0,
          "operator exit: x squares off and ends flat");
}

void test_hedge_not_filled()
{
    g_side = "--side=CALL";
    FakeEnvironment env;
    add_otm_strikes(env);
    env.venue.never_fill.insert(ins_hedge_ce);
    const int code = run_cli(env, live_args());
    check(code == condor_exit_failed && env.venue.orders.size() == 1 &&
              env.venue.orders[0].state == "S_CXL" &&
              read_condor_state_phase(env.state()) == std::string{"FLAT"},
          "hedge unfilled: cancelled, short never sold, exit 1, FLAT");
}

void test_short_not_filled()
{
    g_side = "--side=CALL";
    FakeEnvironment env;
    add_otm_strikes(env);
    env.venue.never_fill.insert(ins_otm_ce);
    const int code = run_cli(env, live_args());
    check(code == condor_exit_manual_action && env.venue.net(ins_otm_ce) == 0 &&
              env.venue.net(ins_hedge_ce) == 0 &&
              read_condor_state_phase(env.state()) == std::string{"MANUAL"},
          "short unfilled: hedge sold back, exit 4, MANUAL");
}

// ---------------------------------------------------------------------------
// LIVE-TR-017
// ---------------------------------------------------------------------------

bool call_flat(const FakeEnvironment& env)
{
    return env.venue.net(ins_otm_ce) == 0 && env.venue.net(ins_hedge_ce) == 0;
}

std::size_t count_orders(const FakeVenue& v, std::uint64_t ins, bool buy)
{
    std::size_t n = 0;
    for (const VenueOrder& o : v.orders) {
        n += o.ins == ins && o.buy == buy ? 1 : 0;
    }
    return n;
}

void test_tr017_capture_arguments()
{
    g_side = "--side=CALL";
    {
        const auto r = parse(live_args());
        check(std::holds_alternative<CaptureOptions>(r) &&
                  std::get<CaptureOptions>(r).base.short_reprice_tries == 3 &&
                  std::get<CaptureOptions>(r).base.short_max_slip_paise == 300,
              "tr017 args: defaults 3 re-prices, Rs 3.00 max slip");
    }
    {
        std::vector<std::string> a = live_args();
        a.emplace_back("--short-reprice-tries=1");
        a.emplace_back("--short-max-slip=5");
        const auto r = parse(a);
        check(std::holds_alternative<CaptureOptions>(r) &&
                  std::get<CaptureOptions>(r).base.short_reprice_tries == 1 &&
                  std::get<CaptureOptions>(r).base.short_max_slip_paise == 500,
              "tr017 args: re-price options forwarded to the shared parser");
    }
    for (const std::string bad :
         {std::string{"--short-reprice-tries=6"}, std::string{"--short-max-slip=21"}}) {
        std::vector<std::string> a = live_args();
        a.push_back(bad);
        check(std::holds_alternative<DrillArgFailure>(parse(a)), "tr017 args: refused " + bad);
    }
    {
        FakeEnvironment env;
        add_otm_strikes(env);
        env.config.set(std::string{key_uncertain_resolve_ms}, "70000");
        check(run_cli(env, live_args()) == condor_exit_setup_failed && env.venue.requests.empty() &&
                  contains(env.all_output(), "key=LT_STRATEGY_UNCERTAIN_RESOLVE_MS"),
              "tr017 config: resolve window out of range refused before any request");
    }
}

// (i) Uncertain send, the order is in the book.
void test_capture_uncertain_found()
{
    g_side = "--side=CALL";
    FakeEnvironment env;
    add_otm_strikes(env);
    env.venue.unknown_place_for = ins_otm_ce;
    env.venue.unknown_place_records = true;
    const int code = run_cli(env, live_args());
    const std::string all = env.all_output();
    check(code == condor_exit_pass && env.venue.orders.size() == 4 && call_flat(env) &&
              contains(all, "capture event=UNCERTAIN_RESOLVED result=FOUND leg=SHORT_CE side=SELL "
                            "state=FILLED filled=65") &&
              !contains(all, "MANUAL_ACTION_REQUIRED"),
          "capture uncertain found: resolved FOUND, run continues, flat, exit 0");
}

// (ii) Uncertain send, absent: not placed, re-placed.
void test_capture_uncertain_absent()
{
    g_side = "--side=CALL";
    FakeEnvironment env;
    add_otm_strikes(env);
    env.venue.unknown_place_for = ins_otm_ce;
    const int code = run_cli(env, live_args());
    const std::string all = env.all_output();
    check(code == condor_exit_pass && env.venue.orders.size() == 4 && call_flat(env) &&
              contains(all, "capture event=UNCERTAIN_RESOLVED result=ABSENT leg=SHORT_CE") &&
              contains(all, "capture event=REPRICE leg=SHORT_CE attempt=1 qty=65 limit_paise=7900") &&
              env.venue.orders[1].ins == ins_otm_ce && env.venue.orders[1].state == "S_FILL",
          "capture uncertain absent: not placed, re-placed with a new tag, exit 0");
}

// (iii) Uncertain send, book unreadable: MANUAL as before.
void test_capture_uncertain_unreadable()
{
    g_side = "--side=CALL";
    FakeEnvironment env;
    add_otm_strikes(env);
    env.venue.unknown_place_for = ins_otm_ce;
    env.venue.book_down_on_unknown = true;
    const int code = run_cli(env, live_args());
    const std::string all = env.all_output();
    check(code == condor_exit_manual_action && env.venue.orders.size() == 1 &&
              read_condor_state_phase(env.state()) == std::string{"MANUAL"} &&
              contains(all, "capture event=UNCERTAIN_RESOLVED result=UNREADABLE leg=SHORT_CE") &&
              contains(all, "step=SHORT result=FAIL error=ORDER_UNCERTAIN"),
          "capture uncertain unreadable: stop at once, MANUAL");
}

// (iv) One failed book read mid-window: no effect.
void test_capture_book_read_fails_once()
{
    g_side = "--side=CALL";
    FakeEnvironment env;
    add_otm_strikes(env);
    env.venue.fail_book_when_orders = 2;
    env.venue.fail_book_count = 1;
    const int code = run_cli(env, live_args());
    const std::string all = env.all_output();
    check(code == condor_exit_pass && env.venue.orders.size() == 4 && call_flat(env) &&
              env.venue.failed_book_reads == 1 &&
              contains(all, "capture event=BOOK_READ result=FAIL") && !contains(all, "certain=NO") &&
              !contains(all, "event=CANCEL") && !contains(all, "event=REPRICE"),
          "capture book read fails once: logged, no effect, exit 0");
}

// (v) Re-priced and filled on the 2nd try.
void test_capture_reprice_second_try()
{
    g_side = "--side=CALL";
    FakeEnvironment env;
    add_otm_strikes(env);
    env.venue.price[ins_otm_ce] = 7850;
    const int code = run_hooked(env, [](FakeEnvironment& e) {
        if (e.venue.orders.size() >= 2) {
            e.ltps[605] = 7850;
        }
    });
    const std::string all = env.all_output();
    check(code == condor_exit_pass && call_flat(env) && env.venue.orders.size() == 5 &&
              env.venue.orders[1].state == "S_CXL" && env.venue.orders[1].limit == 7900 &&
              env.venue.orders[2].ins == ins_otm_ce && !env.venue.orders[2].buy &&
              env.venue.orders[2].limit == 7750 && env.venue.orders[2].state == "S_FILL" &&
              contains(all, "capture event=REPRICE leg=SHORT_CE attempt=1 qty=65 limit_paise=7750 "
                            "first_limit_paise=7900") &&
              contains(all, "leg=SHORT_CE qty=65 entry_paise=7850 stop_paise=9850"),
          "capture re-price: cancelled, re-placed at 77.50, filled; stop from the fill");
}

// (vi) Re-price beyond the max slip: unwind as before.
void test_capture_reprice_beyond_slip()
{
    g_side = "--side=CALL";
    FakeEnvironment env;
    add_otm_strikes(env);
    env.venue.price[ins_otm_ce] = 7000;
    const int code = run_hooked(env, [](FakeEnvironment& e) {
        if (e.venue.orders.size() >= 2) {
            e.ltps[605] = 7000;
        }
    });
    const std::string all = env.all_output();
    check(code == condor_exit_manual_action && call_flat(env) &&
              count_orders(env.venue, ins_otm_ce, false) == 1 &&
              read_condor_state_phase(env.state()) == std::string{"MANUAL"} &&
              contains(all, "capture event=REPRICE leg=SHORT_CE attempt=1 qty=65 limit_paise=6900 "
                            "first_limit_paise=7900 result=STOP error=BEYOND_MAX_SLIP") &&
              contains(all, "step=SHORT result=FAIL error=NOT_FILLED"),
          "capture re-price beyond slip: no second SELL; hedge sold back; exit 4");
}

// (vii) Partial fill, then the remainder re-priced.
void test_capture_reprice_partial()
{
    g_side = "--side=CALL";
    FakeEnvironment env;
    add_otm_strikes(env);
    env.venue.partial_fill[ins_otm_ce] = 65;
    g_extra = {"--lots=3"};
    const int code = run_hooked(env, [](FakeEnvironment& e) {
        if (e.venue.orders.size() >= 2) {
            e.ltps[605] = 7800;
            e.venue.price[ins_otm_ce] = 7800;
        }
    });
    g_extra.clear();
    const std::string all = env.all_output();
    bool buyback = false;
    for (const VenueOrder& o : env.venue.orders) {
        buyback = buyback || (o.ins == ins_otm_ce && o.buy && o.qty == 195 && o.filled == 195);
    }
    // --lots=3: (65 x 80.00 + 130 x 78.00) / 195 = 78.6666 -> 78.66 (rounded down); stop + 20.
    check(code == condor_exit_pass && call_flat(env) && env.venue.orders[1].filled == 65 &&
              env.venue.orders[1].state == "S_CXL" && env.venue.orders[2].qty == 130 &&
              env.venue.orders[2].limit == 7700 && env.venue.orders[2].filled == 130 &&
              contains(all, "leg=SHORT_CE qty=195 entry_paise=7866 stop_paise=9866") && buyback,
          "capture partial: 65 + 130 re-priced; weighted entry; exit buys back 195");
}

void test_capture_short_reprice_counts()
{
    g_side = "--side=CALL";
    FakeEnvironment env;
    add_otm_strikes(env);
    env.venue.never_fill.insert(ins_otm_ce);
    std::vector<std::string> a = live_args();
    a.emplace_back("--short-reprice-tries=2");
    const int code = run_cli(env, a);
    check(code == condor_exit_manual_action && call_flat(env) &&
              count_orders(env.venue, ins_otm_ce, false) == 3 &&
              contains(env.all_output(), "capture event=REPRICE leg=SHORT_CE attempt=2"),
          "capture re-price: --short-reprice-tries=2 -> 1 + 2 SELLs, then unwound");
}

void test_refusals()
{
    g_side = "--side=CALL";
    {
        FakeEnvironment env;
        add_otm_strikes(env);
        env.files["syn/state.json"] = R"({"phase":"OPEN","legs":[]})";
        check(run_cli(env, live_args()) == condor_exit_refused && env.credential_reads == 0 &&
                  contains(env.all_output(), "state_error=OPEN_STATE_FOUND"),
              "refusal: a state file not FLAT blocks a new start");
    }
    {
        FakeEnvironment env;
        add_otm_strikes(env);
        env.config.set("LT_STRATEGY_PLACE_STATIC_STRINGS", "seg:SEGA,productType:MIS");
        check(run_cli(env, live_args()) == condor_exit_setup_failed && env.credential_reads == 0 &&
                  env.venue.requests.empty() &&
                  contains(env.all_output(), "PRODUCT_TYPE_NOT_IN_ORDERS"),
              "refusal: orders not carrying productType:NRML");
    }
    {
        FakeEnvironment env;
        add_otm_strikes(env);
        std::vector<std::string> a = live_args();
        a.emplace_back("--hedge-ce-strike=25100");  // Only 50 points beyond the short.
        check(run_cli(env, a) == condor_exit_setup_failed &&
                  contains(env.all_output(), "HEDGE_STRIKE_OUT_OF_RANGE"),
              "refusal: hedge must be 100+ points beyond the short");
    }
    for (const std::uint32_t minute : {9U * 60U + 10U, 15U * 60U + 15U}) {
        FakeEnvironment env;
        add_otm_strikes(env);
        env.start_minute = minute;
        check(run_cli(env, live_args()) == condor_exit_refused && env.credential_reads == 0,
              "refusal: no entry before 09:15 or from the exit time on");
    }
}


void test_kill_switch()
{
    {
        FakeEnvironment env;
        g_side = "--side=CALL";
        add_otm_strikes(env);
        env.config.set("LT_KILL_SWITCH_FILE", "syn/kill.json");
        env.files["syn/kill.json"] = R"({"date":"2026-10-07","reason":"MTM_CAP"})";
        check(run_cli(env, live_args()) == condor_exit_refused && env.credential_reads == 0 &&
                  env.venue.requests.empty() && contains(env.all_output(), "KILL_SWITCH_ACTIVE"),
              "kill switch: active today -> no entry, no credential, no request");
    }
    {
        FakeEnvironment env;
        g_side = "--side=CALL";
        add_otm_strikes(env);
        env.config.set("LT_KILL_SWITCH_FILE", "syn/kill.json");
        env.files["syn/kill.json"] = R"({"date":"2026-10-06","reason":"MANUAL"})";
        env.venue.never_fill = {ins_hedge_ce, ins_hedge_pe};
        check(run_cli(env, live_args()) != condor_exit_refused,
              "kill switch: yesterday's file does not block today");
    }
    {
        FakeEnvironment env;
        g_side = "--side=CALL";
        add_otm_strikes(env);
        env.start_minute = 14 * 60;
        env.config.set("LT_KILL_SWITCH_FILE", "syn/kill.json");
        const int code = run_hooked(env, [](FakeEnvironment& e) {
            if (e.venue.orders.size() >= 2 && e.files.count("syn/kill.json") == 0) {
                e.files["syn/kill.json"] = R"({"date":"2026-10-07","reason":"MTM_CAP"})";
            }
        });
        const std::string all = env.all_output();
        check(code == condor_exit_pass && contains(all, "capture event=KILL_SWITCH") &&
                  !contains(all, "event=TIME_EXIT") && env.venue.net(ins_otm_ce) == 0 && env.venue.net(ins_hedge_ce) == 0,
              "kill switch: trips mid-run -> every leg squared off, flat, exit 0");
    }
}

// LIVE-TR-018: this run's own kill file (the P&L page Exit button).
void test_run_kill_file()
{
    {
        FakeEnvironment env;
        g_side = "--side=CALL";
        add_otm_strikes(env);
        env.config.set("LT_RUN_KILL_FILE", "syn/run_kill.json");
        env.files["syn/run_kill.json"] = R"({"date":"2026-10-07","reason":"OWNER_PAGE_EXIT"})";
        check(run_cli(env, live_args()) == condor_exit_refused && env.credential_reads == 0 &&
                  env.venue.requests.empty() && contains(env.all_output(), "RUN_KILL_ACTIVE"),
              "run kill: active today at start -> refused, no credential, no request");
    }
    {
        FakeEnvironment env;
        g_side = "--side=CALL";
        add_otm_strikes(env);
        env.config.set("LT_RUN_KILL_FILE", "syn/run_kill.json");
        env.files["syn/run_kill.json"] = R"({"date":"2026-10-06","reason":"OWNER_PAGE_EXIT"})";
        env.venue.never_fill = {ins_hedge_ce, ins_hedge_pe};
        check(run_cli(env, live_args()) != condor_exit_refused,
              "run kill: yesterday's file does not block today");
    }
    {
        FakeEnvironment env;
        g_side = "--side=CALL";
        add_otm_strikes(env);
        env.start_minute = 14 * 60;
        env.config.set("LT_KILL_SWITCH_FILE", "syn/kill.json");
        env.config.set("LT_RUN_KILL_FILE", "syn/run_kill.json");
        const int code = run_hooked(env, [](FakeEnvironment& e) {
            if (e.venue.orders.size() >= 2 && e.files.count("syn/run_kill.json") == 0) {
                e.files["syn/run_kill.json"] = R"({"date":"2026-10-07","reason":"OWNER_PAGE_EXIT"})";
            }
        });
        const std::string all = env.all_output();
        check(code == condor_exit_pass && contains(all, "capture event=RUN_KILL") &&
                  !contains(all, "event=KILL_SWITCH") && !contains(all, "event=TIME_EXIT") &&
                  env.venue.net(ins_otm_ce) == 0 && env.venue.net(ins_hedge_ce) == 0,
              "run kill: trips mid-run -> short and hedge squared off, flat, exit 0");
    }
    {
        FakeEnvironment env;
        g_side = "--side=CALL";
        add_otm_strikes(env);
        env.config.set("LT_RUN_KILL_FILE", std::string{"bad"} + '\x01' + "path");
        check(run_cli(env, live_args()) == condor_exit_setup_failed && env.venue.requests.empty() &&
                  contains(env.all_output(), "key=LT_RUN_KILL_FILE"),
              "run kill: an invalid path is refused before any request");
    }
}

void test_stale_alert_only()
{
    FakeEnvironment env;
    g_side = "--side=CALL";
    add_otm_strikes(env);
    env.start_minute = 14 * 60;
    env.config.set("LT_STALE_ACTION", "ALERT");
    const int code = run_hooked(env, [](FakeEnvironment& e) {
        if (e.venue.orders.size() >= 2 && !e.frozen_at_ns) {
            e.frozen_at_ns = e.utc_now_ns();  // The recorder stops writing.
        }
    });
    const std::string all = env.all_output();
    check(code == condor_exit_pass && contains(all, "capture event=FEED_STALE action=ALERT_ONLY") &&
              contains(all, "event=TIME_EXIT") &&
              all.find("event=FEED_STALE") == all.rfind("event=FEED_STALE") && env.venue.net(ins_otm_ce) == 0 && env.venue.net(ins_hedge_ce) == 0,
          "stale alert: logged once, the run keeps holding until the time exit, then flat");
}

void test_stale_feed_exit()
{
    FakeEnvironment env;
    g_side = "--side=CALL";
    add_otm_strikes(env);
    env.start_minute = 14 * 60;
    const int code = run_hooked(env, [](FakeEnvironment& e) {
        if (e.venue.orders.size() >= 2 && !e.frozen_at_ns) {
            e.frozen_at_ns = e.utc_now_ns();
        }
    });
    const std::string all = env.all_output();
    check(code == condor_exit_pass && contains(all, "capture event=FEED_STALE") &&
              !contains(all, "event=TIME_EXIT") && env.venue.net(ins_otm_ce) == 0 && env.venue.net(ins_hedge_ce) == 0,
          "stale (default EXIT): squared off on a stale snapshot, flat");
}

void test_stale_backup_feed()
{
    FakeEnvironment env;
    g_side = "--side=CALL";
    add_otm_strikes(env);
    env.start_minute = 14 * 60;
    env.config.set("LT_LTP_BACKUP_FILE", "syn/ltp_backup.json");
    env.backup_live = true;
    const int code = run_hooked(env, [](FakeEnvironment& e) {
        if (e.venue.orders.size() >= 2 && !e.frozen_at_ns) {
            e.frozen_at_ns = e.utc_now_ns();
        }
    });
    const std::string all = env.all_output();
    check(code == condor_exit_pass && contains(all, "capture event=FEED_BACKUP") &&
              !contains(all, "event=FEED_STALE") && contains(all, "event=TIME_EXIT"),
          "backup feed: quotes switch to the backup file, no stale event");
}

void test_stale_action_invalid()
{
    FakeEnvironment env;
    g_side = "--side=CALL";
    add_otm_strikes(env);
    env.config.set("LT_STALE_ACTION", "MAYBE");
    const int code = run_cli(env, live_args());
    check(code == condor_exit_setup_failed && env.venue.orders.empty(),
          "stale action: an unknown value is refused before any order");
}

}  // namespace

// Strategies 18/19 (LIVE-TR-016): 2 lots ATM, stop at 1.5x the fill.
void test_atm_dry_run()
{
    g_side = "--side=CALL";
    FakeEnvironment env;
    std::vector<std::string> a = common_args();
    for (const char* s : {"--dry-run", "--side=CALL", "--otm-steps=0", "--sl-percent=50", "--lots=2"}) {
        a.emplace_back(s);
    }
    const int code = run_cli(env, a);
    const std::string all = env.all_output();
    check(code == condor_exit_pass && env.venue.requests.empty() &&
              contains(all, "qty=130 lots=2 sl_percent=50 product=NRML") &&
              contains(all, "leg=SHORT_CE strike_paise=2500000 qty=130 ltp_paise=10000 "
                            "side=SELL limit_paise=9900 stop_if_filled_at_limit_paise=14850"),
          "ATM dry run: SELL 130 at the ATM strike, stop 1.5x the limit");
}

void test_atm_stop_percent()
{
    g_side = "--side=CALL";
    g_extra = {"--otm-steps=0", "--sl-percent=50", "--lots=2"};
    FakeEnvironment env;
    env.start_minute = 14 * 60;
    const int code = run_hooked(env, [](FakeEnvironment& e) {
        if (e.venue.orders.size() >= 2) {
            e.ltps[601] = 15000;
            e.venue.price[ins_short_ce] = 15000;
        }
    });
    g_extra.clear();
    const std::string all = env.all_output();
    check(code == condor_exit_pass &&
              contains(all, "leg=SHORT_CE qty=130 entry_paise=10000 stop_paise=15000") &&
              contains(all, "event=STOP_LOSS leg=SHORT_CE ltp_paise=15000 stop_paise=15000"),
          "ATM stop: filled at 100, stop at 150 (1.5x), squared off");
    check(env.venue.orders.size() == 4 && env.venue.orders[1].ins == ins_short_ce &&
              !env.venue.orders[1].buy && env.venue.orders[1].qty == 130 &&
              env.venue.orders[2].ins == ins_short_ce && env.venue.orders[2].buy &&
              env.venue.orders[2].limit == 15300 && env.venue.orders[3].ins == ins_hedge_ce &&
              !env.venue.orders[3].buy,
          "ATM stop: short bought back at min(LTP + 3, fill + sl + 5), then hedge sold");
    check(contains(all, "summary outcome=PASS realised_paise=" + std::to_string(-5000 * 130)),
          "ATM stop: realised loss 50 points x 130");
}

void test_atm_put_pass()
{
    g_side = "--side=PUT";
    g_extra = {"--otm-steps=0", "--sl-percent=50", "--lots=2"};
    FakeEnvironment env;
    const int code = run_cli(env, live_args());
    g_extra.clear();
    const std::vector<std::pair<std::uint64_t, bool>> expected{
        {ins_hedge_pe, true}, {ins_short_pe, false}, {ins_short_pe, true}, {ins_hedge_pe, false}};
    const std::string all = env.all_output();
    check(code == condor_exit_pass && order_sequence(env.venue) == expected &&
              contains(all, "leg=SHORT_PE qty=130 entry_paise=9000 stop_paise=13500") &&
              contains(all, "event=TIME_EXIT") && env.venue.net(ins_short_pe) == 0 &&
              env.venue.net(ins_hedge_pe) == 0,
          "ATM PUT pass: hedge, SELL 130 ATM PE, stop 1.5x, time exit flat");
}

// LIVE-TR-023 (Strategy 26): --expiry-rank. 0 (default) keeps the nearest expiry; 1 takes the next
// expiry both masters list; a rank with no such expiry is refused before any order.
void test_expiry_rank()
{
    g_side = "--side=PUT";
    const auto dry = [](FakeEnvironment& env, std::initializer_list<const char*> extra) {
        std::vector<std::string> a = common_args();
        a.emplace_back("--dry-run");
        a.emplace_back("--side=PUT");
        a.emplace_back("--otm-steps=0");
        for (const char* s : extra) {
            a.emplace_back(s);
        }
        return run_cli(env, a);
    };
    {
        FakeEnvironment env;
        const int code = dry(env, {});
        check(code == condor_exit_pass &&
                  contains(env.all_output(), "expiry=2026-10-13 expiry_rank=0 spot_paise="),
              "expiry rank: default is the nearest expiry (rank 0), unchanged");
    }
    {
        FakeEnvironment env;
        const int code = dry(env, {"--expiry-rank=0"});
        check(code == condor_exit_pass && contains(env.all_output(), "expiry=2026-10-13 expiry_rank=0"),
              "expiry rank: --expiry-rank=0 is the nearest expiry");
    }
    {
        FakeEnvironment env;  // 2026-10-20 is in the Dhan master only: no second expiry in both.
        const int code = dry(env, {"--expiry-rank=1"});
        check(code == condor_exit_setup_failed && env.venue.requests.empty() &&
                  contains(env.all_output(), "EXPIRY_NOT_FOUND"),
              "expiry rank: rank 1 without a second expiry in both masters is refused");
    }
    {
        FakeEnvironment env;
        env.files["syn/dhan.csv"] += "614,UNDX,OPTX,2026-10-20,24000,P,65,0.05\n";
        env.files["syn/xts.csv"] += "9611,UNDX,OPTX,2026-10-20,25000,C,65,0.05\n"
                                    "9612,UNDX,OPTX,2026-10-20,25000,P,65,0.05\n"
                                    "9614,UNDX,OPTX,2026-10-20,24000,P,65,0.05\n";
        env.ltps[612] = 12000;
        const int code = dry(env, {"--expiry-rank=1"});
        const std::string all = env.all_output();
        check(code == condor_exit_pass && env.venue.requests.empty() &&
                  contains(all, "expiry=2026-10-20 expiry_rank=1") &&
                  contains(all, "leg=SHORT_PE strike_paise=2500000 qty=65 ltp_paise=12000") &&
                  contains(all, "leg=HEDGE_PE strike_paise=2400000"),
              "expiry rank: rank 1 plans the short and hedge on the next expiry (2026-10-20)");
    }
    for (const char* bad : {"--expiry-rank=2", "--expiry-rank=x", "--expiry-rank="}) {
        FakeEnvironment env;
        const int code = dry(env, {bad});
        check(code != condor_exit_pass && env.venue.requests.empty() && env.credential_reads == 0,
              std::string{"expiry rank: "} + bad + " is refused");
    }
    {
        const std::vector<std::string> a{"--side=PUT", "--expiry-rank=1", "--expiry-rank=1"};
        const std::vector<std::string_view> v{a.begin(), a.end()};
        const auto parsed = parse_capture_arguments(v);
        check(std::holds_alternative<DrillArgFailure>(parsed) &&
                  std::get<DrillArgFailure>(parsed).kind == DrillArgError::DUPLICATE,
              "expiry rank: a duplicate --expiry-rank is refused");
    }
}

int main()
{
    test_pricing();
    test_arguments();
    test_dry_run("--side=CALL");
    test_dry_run("--side=PUT");
    test_pass_time_exit("--side=CALL");
    test_pass_time_exit("--side=PUT");
    test_stop_loss();
    test_operator_exit();
    test_hedge_not_filled();
    test_short_not_filled();
    test_tr017_capture_arguments();
    test_capture_uncertain_found();
    test_capture_uncertain_absent();
    test_capture_uncertain_unreadable();
    test_capture_book_read_fails_once();
    test_capture_reprice_second_try();
    test_capture_reprice_beyond_slip();
    test_capture_reprice_partial();
    test_capture_short_reprice_counts();
    test_refusals();
    test_kill_switch();
    test_run_kill_file();
    test_stale_alert_only();
    test_stale_feed_exit();
    test_stale_backup_feed();
    test_stale_action_invalid();
    test_atm_dry_run();
    test_atm_stop_percent();
    test_atm_put_pass();
    test_expiry_rank();
    return lt_test::finish("test_vol_capture");
}

