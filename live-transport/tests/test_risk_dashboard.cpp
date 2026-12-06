// The read-only risk surveillance dashboard at its offline boundaries
// (LIVE-TR-007; ADR-0005 H4-H10):
// - Black-Scholes prices and Greeks against reference values (ATM, in and out
//   of the money, deep in and deep out, at expiry), put-call parity, and
//   finite-difference checks of every Greek;
// - time to expiry, the IST calendar, market status, and the ATM strike;
// - delta-normal VaR, the stress grid, portfolio aggregation, and margin
//   utilization;
// - the injected positions and balance vocabulary and the strict JSON readers
//   (empty, multi-leg, missing, null, malformed, oversized, deep input);
// - the health-file spot reader and its staleness rules;
// - the console frame (no escape sequence from a payload, nothing outside the
//   allow-list);
// - the command-line driver against in-memory ports: the guard, every request
//   a full run sends (one session POST, then GETs only), stale data on a
//   failed fetch, and the refusals.
// No socket is opened and no request reaches a network stack. Hosts are RFC
// 2606 reserved names; every credential, name, id, and value is synthetic.

#include "test_support.hpp"

#include <live_transport/risk_dashboard.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <string>
#include <vector>

using namespace live_transport;
using namespace trading_platform::adapters;
using lt_test::check;
using std::chrono::milliseconds;

namespace {

// Synthetic values. None is a real credential, name, id, or endpoint.
constexpr std::string_view base_uri = "https://api.example.com/v1";
constexpr std::string_view session_path = "/s/login";
constexpr std::string_view positions_path = "/s/pos";
constexpr std::string_view balance_path = "/s/bal";
constexpr std::string_view gate_id = "GATE-SYNTH-RISK";
constexpr std::string_view cred_a = "SYNAPPK1";
constexpr std::string_view cred_b = "SYNSECR2";
constexpr std::string_view session_value = "TOKSYN9";
constexpr std::string_view dealer = "DLR01A";
constexpr std::int64_t monday_1330_ist = 1791187200;  // 2026-10-05 08:00:00 UTC

bool near(double a, double b, double tolerance)
{
    return std::isfinite(a) && std::fabs(a - b) <= tolerance;
}

bool contains(std::string_view haystack, std::string_view needle)
{
    return haystack.find(needle) != std::string_view::npos;
}

std::vector<std::string_view> view_of(const std::vector<std::string>& args)
{
    return {args.begin(), args.end()};
}

// ---------------------------------------------------------------------------
// Vocabulary, masters, and payloads
// ---------------------------------------------------------------------------

void set_session_vocabulary(MapConfigSource& s)
{
    s.set(std::string{key_drill_session_app_key_field}, "fa");
    s.set(std::string{key_drill_session_secret_field}, "fs");
    s.set(std::string{key_drill_token_path}, "result.tok");
    s.set(std::string{key_drill_auth_header}, "X-Synth-Auth");
}

void set_risk_vocabulary(MapConfigSource& s)
{
    s.set(std::string{key_risk_positions_array_path}, "result.rows");
    s.set(std::string{key_risk_field_instrument_id}, "iid");
    s.set(std::string{key_risk_field_symbol}, "sym");
    s.set(std::string{key_risk_field_segment}, "seg");
    s.set(std::string{key_risk_field_buy_qty}, "bq");
    s.set(std::string{key_risk_field_sell_qty}, "sq");
    s.set(std::string{key_risk_field_net_qty}, "nq");
    s.set(std::string{key_risk_field_buy_avg}, "ba");
    s.set(std::string{key_risk_field_sell_avg}, "sa");
    s.set(std::string{key_risk_field_net_avg}, "na");
    s.set(std::string{key_risk_field_realized}, "rp");
    s.set(std::string{key_risk_field_unrealized}, "up");
    s.set(std::string{key_risk_balance_available_path}, "result.list.0.lim.avail");
    s.set(std::string{key_risk_balance_utilized_paths}, "result.list.0.lim.span,result.list.0.lim.expo");
    s.set(std::string{key_risk_balance_collateral_path}, "result.list.0.lim.coll");
    s.set(std::string{key_risk_positions_static_params}, "view:NetSyn");
    s.set(std::string{key_risk_client_id_param}, "cid");
}

void set_master_formats(MapConfigSource& s)
{
    s.set("LT_MAP_DHAN_DELIMITER", "COMMA");
    s.set("LT_MAP_DHAN_HEADER", "YES");
    s.set("LT_MAP_DHAN_COL_ID", "ID");
    s.set("LT_MAP_DHAN_COL_UNDERLYING", "SYMBOL");
    s.set("LT_MAP_DHAN_COL_KIND", "TYPE");
    s.set("LT_MAP_DHAN_COL_EXPIRY", "EXPIRY");
    s.set("LT_MAP_DHAN_COL_STRIKE", "STRIKE");
    s.set("LT_MAP_DHAN_COL_OPTION_TYPE", "OPT");
    s.set("LT_MAP_DHAN_COL_LOT_SIZE", "LOT");
    s.set("LT_MAP_DHAN_UNDERLYING_VALUE", "NIFTY");
    s.set("LT_MAP_DHAN_KIND_VALUE", "OPTIDX");
    s.set("LT_MAP_DHAN_CALL_VALUE", "CE");
    s.set("LT_MAP_DHAN_PUT_VALUE", "PE");
    s.set("LT_MAP_XTS_DELIMITER", "PIPE");
    s.set("LT_MAP_XTS_HEADER", "YES");
    s.set("LT_MAP_XTS_COL_ID", "InstId");
    s.set("LT_MAP_XTS_COL_UNDERLYING", "Name");
    s.set("LT_MAP_XTS_COL_KIND", "Series");
    s.set("LT_MAP_XTS_COL_EXPIRY", "Expiry");
    s.set("LT_MAP_XTS_COL_STRIKE", "StrikePrice");
    s.set("LT_MAP_XTS_COL_OPTION_TYPE", "OptionType");
    s.set("LT_MAP_XTS_COL_LOT_SIZE", "LotSize");
    s.set("LT_MAP_XTS_UNDERLYING_VALUE", "NIFTY");
    s.set("LT_MAP_XTS_KIND_VALUE", "OPT");
    s.set("LT_MAP_XTS_CALL_VALUE", "CALL");
    s.set("LT_MAP_XTS_PUT_VALUE", "PUT");
}

constexpr std::string_view dhan_master =
    "ID,SYMBOL,TYPE,EXPIRY,STRIKE,OPT,LOT\n"
    "101,NIFTY,OPTIDX,2026-10-06,22450,CE,65\n"
    "102,NIFTY,OPTIDX,2026-10-06,22450,PE,65\n"
    "103,NIFTY,OPTIDX,2026-10-06,22600,CE,65\n";

constexpr std::string_view xts_master =
    "InstId|Name|Series|Expiry|StrikePrice|OptionType|LotSize\n"
    "7770101|NIFTY|OPT|2026-10-06|22450|CALL|65\n"
    "7770102|NIFTY|OPT|2026-10-06|22450|PUT|65\n"
    "7770103|NIFTY|OPT|2026-10-06|22600|CALL|65\n";

MapConfigSource full_environment()
{
    MapConfigSource s;
    lt_test::set_recommended_limits(s);
    set_session_vocabulary(s);
    set_risk_vocabulary(s);
    set_master_formats(s);
    return s;
}

RiskVocabulary vocabulary()
{
    MapConfigSource s;
    set_risk_vocabulary(s);
    return std::get<RiskVocabulary>(load_risk_vocabulary(s));
}

// A short straddle (both legs mixed number and string forms), a long OTM
// call, and one row the masters do not know.
constexpr std::string_view positions_body = R"({"type":"success","result":{"rows":[
 {"iid":"7770101","sym":"NIFTY06OCT22450CE","seg":"NSEFO","bq":"0","sq":"65","nq":"-65",
  "ba":"0","sa":"80.50","na":"80.50","rp":"0","up":"243.75"},
 {"iid":7770102,"sym":"NIFTY06OCT22450PE","seg":"NSEFO","bq":0,"sq":65,"nq":-65,
  "ba":0,"sa":60.25,"na":60.25,"rp":0,"up":-120.5},
 {"iid":"7770103","sym":"NIFTY06OCT22600CE","seg":"NSEFO","nq":"65","na":"20.00","up":null},
 {"iid":"7779999","sym":"OTHER","seg":"NSEFO","nq":"0","rp":"150.00"}
]}})";

constexpr std::string_view balance_body =
    R"({"result":{"list":[{"lim":{"avail":"60000.50","span":"30000","expo":10000.25,"coll":"5000"}}]}})";

constexpr std::string_view health_body =
    R"({"status":"running","current_nifty_ltp":22466.4,"current_nifty_ltp_utc_ns":1791187195000000000})";

std::string session_body()
{
    return std::string{R"({"result":{"tok":")"} + std::string{session_value} + "\"}}";
}

DrillRestCredentials rest_credentials()
{
    return DrillRestCredentials{std::move(*Credential::create(std::string{cred_a})),
                                std::move(*Credential::create(std::string{cred_b}))};
}

std::vector<std::string> full_args()
{
    return {"--execute-dashboard",
            "--auth-id=" + std::string{gate_id},
            "--rest-base-uri=" + std::string{base_uri},
            "--session-path=" + std::string{session_path},
            "--positions-path=" + std::string{positions_path},
            "--balance-path=" + std::string{balance_path},
            "--dealer-client-id=" + std::string{dealer},
            "--dhan-master=dhan.csv",
            "--xts-master=xts.txt",
            "--spot-file=health.json",
            "--max-refreshes=2",
            "--no-ansi"};
}

// ---------------------------------------------------------------------------
// Fakes
// ---------------------------------------------------------------------------

class FakeClock final : public DrillClock {
  public:
    std::chrono::steady_clock::time_point now() noexcept override { return now_; }
    void sleep_for(milliseconds d) noexcept override { now_ += d; }
    void advance(milliseconds d) noexcept { now_ += d; }

  private:
    std::chrono::steady_clock::time_point now_{};
};

class FakeRest final : public HttpTransportPort {
  public:
    explicit FakeRest(FakeClock& clock) : clock_{clock} {}

    HttpResult send(const HttpRequest& request) noexcept override
    {
        requests.push_back(request);
        clock_.advance(latency);
        if (results.empty()) {
            return TransportFailure::OUTCOME_UNKNOWN;
        }
        HttpResult r = results.front();
        results.pop_front();
        return r;
    }

    void respond(std::uint16_t status, std::string body)
    {
        results.emplace_back(HttpResponse{status, {}, std::move(body)});
    }
    void fail(TransportFailure failure) { results.emplace_back(failure); }

    std::deque<HttpResult> results;
    std::vector<HttpRequest> requests;
    milliseconds latency{25};

  private:
    FakeClock& clock_;
};

class RestProxy final : public HttpTransportPort {
  public:
    explicit RestProxy(FakeRest& target) : target_{target} {}
    HttpResult send(const HttpRequest& request) noexcept override { return target_.send(request); }

  private:
    FakeRest& target_;
};

// A market-data feed in memory: records every subscription, hands out the
// frames the test queued.
class FakeFeed final : public DhanFeedTransportPort {
  public:
    DhanFeedOpenStatus open(const DhanFeedSubscription& subscription) noexcept override
    {
        opened.push_back(subscription);
        if (connect_on_open) {
            frames.push_back(DhanFeedFrame{DhanFeedFrameKind::CONNECTED, {}});
        }
        return DhanFeedOpenStatus::STARTED;
    }
    std::optional<DhanFeedFrame> poll() noexcept override
    {
        if (frames.empty()) {
            return std::nullopt;
        }
        DhanFeedFrame f = frames.front();
        frames.pop_front();
        return f;
    }
    void close() noexcept override
    {
        ++closes;
        frames.push_back(DhanFeedFrame{DhanFeedFrameKind::DISCONNECTED, {}});
    }

    std::deque<DhanFeedFrame> frames;
    std::vector<DhanFeedSubscription> opened;
    int closes{0};
    bool connect_on_open{true};
};

class FeedProxy final : public DhanFeedTransportPort {
  public:
    explicit FeedProxy(FakeFeed& target) : target_{target} {}
    DhanFeedOpenStatus open(const DhanFeedSubscription& s) noexcept override { return target_.open(s); }
    std::optional<DhanFeedFrame> poll() noexcept override { return target_.poll(); }
    void close() noexcept override { target_.close(); }

  private:
    FakeFeed& target_;
};

// A Ticker packet: code, length, segment, security id, binary32 price, time.
std::vector<std::uint8_t> ticker_packet(std::uint8_t segment, std::int32_t id, float price)
{
    std::vector<std::uint8_t> b(16, 0);
    b[0] = 2;
    b[1] = 16;
    b[3] = segment;
    std::uint32_t u = 0;
    std::memcpy(&u, &id, 4);
    for (int i = 0; i < 4; ++i) {
        b[4 + i] = static_cast<std::uint8_t>(u >> (8 * i));
    }
    std::memcpy(&u, &price, 4);
    for (int i = 0; i < 4; ++i) {
        b[8 + i] = static_cast<std::uint8_t>(u >> (8 * i));
    }
    return b;
}

class FakeEnvironment final : public RiskEnvironment {
  public:
    FakeEnvironment() : rest{fake_clock}
    {
        files["dhan.csv"] = std::string{dhan_master};
        files["xts.txt"] = std::string{xts_master};
        spot = SpotFile{std::string{health_body}, std::chrono::seconds{2}};
    }

    std::optional<SpotFile> ltp_snapshot;

    const ConfigSource& configuration() noexcept override { return config; }

    std::variant<DrillRestCredentials, DrillCredentialFailure> take_rest_credentials() noexcept override
    {
        ++credential_reads;
        if (credential_failure) {
            return *credential_failure;
        }
        return rest_credentials();
    }

    std::variant<std::unique_ptr<HttpTransportPort>, StartupError>
    make_rest_transport(const RestConfig& /*config*/) noexcept override
    {
        ++transports;
        return std::unique_ptr<HttpTransportPort>{std::make_unique<RestProxy>(rest)};
    }

    std::variant<WinDhanFeedTransport::Credentials, DrillCredentialFailure> take_feed_credentials() noexcept override
    {
        ++feed_credential_reads;
        return WinDhanFeedTransport::Credentials{std::move(*Credential::create("SYNFEEDC1")),
                                                 std::move(*Credential::create("SYNFEEDT2"))};
    }

    std::variant<std::unique_ptr<DhanFeedTransportPort>, StartupError>
    make_feed_transport(const StreamConfig& /*config*/, DhanVocabulary /*vocabulary*/,
                        WinDhanFeedTransport::Credentials /*credentials*/) noexcept override
    {
        ++feed_transports;
        return std::unique_ptr<DhanFeedTransportPort>{std::make_unique<FeedProxy>(feed)};
    }

    std::variant<std::string, MasterFileError> read_master(std::string_view path) noexcept override
    {
        ++file_reads;
        const auto it = files.find(std::string{path});
        if (it == files.end()) {
            return MasterFileError::NOT_FOUND;
        }
        return it->second;
    }

    std::optional<SpotFile> read_spot_file(std::string_view path) noexcept override
    {
        ++file_reads;
        if (path.ends_with("ltp_snapshot.json")) {
            return ltp_snapshot;
        }
        if (!spot) {
            return std::nullopt;
        }
        return SpotFile{spot->content, spot->age};
    }

    std::int64_t now_utc_ns() noexcept override { return now_ns; }
    DrillClock& clock() noexcept override { return fake_clock; }

    bool wait_for_stop(milliseconds d) noexcept override
    {
        waits.push_back(d);
        fake_clock.advance(d);
        now_ns += d.count() * 1000000LL;
        return stop_after_waits != 0 && waits.size() >= stop_after_waits;
    }

    void present(std::string_view frame) noexcept override { frames.emplace_back(frame); }
    void err(std::string_view line) noexcept override { err_lines.emplace_back(line); }

    bool write_snapshot(std::string_view path, std::string_view content) noexcept override
    {
        snapshot_paths.emplace_back(path);
        snapshots.emplace_back(content);
        return !snapshot_fails;
    }

    [[nodiscard]] int touches() const noexcept { return credential_reads + transports + file_reads; }

    [[nodiscard]] std::string all_output() const
    {
        std::string all;
        for (const std::string& f : frames) {
            all += f;
        }
        for (const std::string& l : err_lines) {
            all += l + "\n";
        }
        for (const std::string& s : snapshots) {
            all += s;
        }
        return all;
    }

    MapConfigSource config = full_environment();
    FakeClock fake_clock;
    FakeRest rest;
    FakeFeed feed;
    std::map<std::string, std::string> files;
    std::optional<SpotFile> spot;
    std::int64_t now_ns{monday_1330_ist * 1000000000LL};
    std::optional<DrillCredentialFailure> credential_failure;
    std::size_t stop_after_waits{0};
    int credential_reads{0};
    int transports{0};
    int feed_credential_reads{0};
    int feed_transports{0};
    int file_reads{0};
    std::vector<milliseconds> waits;
    std::vector<std::string> frames;
    std::vector<std::string> err_lines;
    std::vector<std::string> snapshot_paths;
    std::vector<std::string> snapshots;
    bool snapshot_fails{false};
};

int run_cli(FakeEnvironment& env, const std::vector<std::string>& args)
{
    const std::vector<std::string_view> views = view_of(args);
    return run_risk_dashboard_cli(views, env);
}

void queue_good_refresh(FakeRest& rest)
{
    rest.respond(200, std::string{positions_body});
    rest.respond(200, std::string{balance_body});
}

// ---------------------------------------------------------------------------
// Black-Scholes
// ---------------------------------------------------------------------------

OptionGreeks greeks(double s, double k, double t, double r, double v, OptionType type)
{
    const std::optional<OptionGreeks> g = black_scholes(OptionInputs{s, k, t, r, v, type});
    return g.value_or(OptionGreeks{NAN, NAN, NAN, NAN, NAN});
}

void check_greeks(const OptionGreeks& g, double price, double delta, double gamma, double vega,
                  double theta, std::string_view what)
{
    const std::string w{what};
    check(near(g.price, price, 1e-6), w + ": price");
    check(near(g.delta, delta, 1e-8), w + ": delta");
    check(near(g.gamma, gamma, 1e-8), w + ": gamma");
    check(near(g.vega_per_pct, vega, 1e-8), w + ": vega per 1%");
    check(near(g.theta_per_day, theta, 1e-8), w + ": theta per day");
}

void test_black_scholes_reference()
{
    // Reference values from an independent implementation (erfc-based).
    // Textbook case: S 42, K 40, T 0.5, r 10%, vol 20% (call 4.76, put 0.81).
    check_greeks(greeks(42, 40, 0.5, 0.10, 0.20, OptionType::CALL), 4.7594223929, 0.7791312909,
                 0.0499626704, 0.0881341506, -0.0124906635, "BS textbook call");
    check_greeks(greeks(42, 40, 0.5, 0.10, 0.20, OptionType::PUT), 0.8085993729, -0.2208687091,
                 0.0499626704, 0.0881341506, -0.0020662315, "BS textbook put");
    // At the money: S = K = 100, T 1, r 5%, vol 20% (call 10.45).
    check_greeks(greeks(100, 100, 1.0, 0.05, 0.20, OptionType::CALL), 10.4505835722, 0.6368306512,
                 0.0187620173, 0.3752403469, -0.0175726782, "BS ATM call");
    check_greeks(greeks(100, 100, 1.0, 0.05, 0.20, OptionType::PUT), 5.5735260223, -0.3631693488,
                 0.0187620173, 0.3752403469, -0.0045421381, "BS ATM put");
    // A NIFTY-sized weekly: spot 22466.4, strike 22450, 26 hours, 6.5%, 13.5%.
    const double t26h = 26.0 / 8760.0;
    check_greeks(greeks(22466.4, 22450, t26h, 0.065, 0.135, OptionType::CALL), 76.772347631,
                 0.5513991951, 0.0023943277, 4.842320936, -32.3637866618, "BS NIFTY weekly call");
    check_greeks(greeks(22466.4, 22450, t26h, 0.065, 0.135, OptionType::PUT), 56.041658082,
                 -0.4486008049, 0.0023943277, 4.842320936, -28.366612675, "BS NIFTY weekly put");

    // Deep in the money: the call is the discounted forward, delta 1.
    const OptionGreeks itm = greeks(100, 50, 0.25, 0.05, 0.20, OptionType::CALL);
    check(near(itm.price, 50.6211099753, 1e-6), "BS deep ITM call: S - K exp(-rT)");
    check(near(itm.delta, 1.0, 1e-9) && near(itm.gamma, 0.0, 1e-9) && near(itm.vega_per_pct, 0.0, 1e-9),
          "BS deep ITM call: delta 1, gamma and vega 0");
    check(near(itm.theta_per_day, -0.0067642315, 1e-8), "BS deep ITM call: theta is the carry");
    const OptionGreeks itm_put = greeks(100, 200, 0.25, 0.05, 0.20, OptionType::PUT);
    check(near(itm_put.price, 97.5155600988, 1e-6) && near(itm_put.delta, -1.0, 1e-9),
          "BS deep ITM put: K exp(-rT) - S, delta -1");
    check(near(itm_put.theta_per_day, 0.027056926, 1e-8), "BS deep ITM put: positive theta");
    // Deep out of the money: worthless, no sensitivity.
    const OptionGreeks otm = greeks(100, 200, 0.25, 0.05, 0.20, OptionType::CALL);
    check(near(otm.price, 0.0, 1e-9) && near(otm.delta, 0.0, 1e-9) && near(otm.gamma, 0.0, 1e-9),
          "BS deep OTM call: price, delta, gamma 0");
    const OptionGreeks otm_put = greeks(100, 50, 0.25, 0.05, 0.20, OptionType::PUT);
    check(near(otm_put.price, 0.0, 1e-9) && near(otm_put.delta, 0.0, 1e-9),
          "BS deep OTM put: price and delta 0");
}

void test_black_scholes_identities()
{
    struct Case {
        double s, k, t, r, v;
    };
    const Case cases[] = {{22466.4, 22450, 26.0 / 8760.0, 0.065, 0.135},
                          {22466.4, 22800, 7.0 / 365.0, 0.065, 0.18},
                          {22466.4, 22000, 30.0 / 365.0, 0.065, 0.11},
                          {100, 100, 1.0, 0.0, 0.3}};
    for (const Case& c : cases) {
        const OptionGreeks call = greeks(c.s, c.k, c.t, c.r, c.v, OptionType::CALL);
        const OptionGreeks put = greeks(c.s, c.k, c.t, c.r, c.v, OptionType::PUT);
        check(near(call.price - put.price, c.s - c.k * std::exp(-c.r * c.t), 1e-6 * c.s),
              "put-call parity");
        check(near(call.delta - put.delta, 1.0, 1e-12), "call delta - put delta = 1");
        check(near(call.gamma, put.gamma, 1e-15) && near(call.vega_per_pct, put.vega_per_pct, 1e-12),
              "call and put share gamma and vega");

        // Central finite differences.
        const double hs = c.s * 1e-4;
        const auto price_at = [&](double s, double t, double v) {
            return greeks(s, c.k, t, c.r, v, OptionType::CALL).price;
        };
        const double fd_delta = (price_at(c.s + hs, c.t, c.v) - price_at(c.s - hs, c.t, c.v)) / (2 * hs);
        check(near(call.delta, fd_delta, 1e-5), "delta matches dPrice/dS");
        const double fd_gamma = (greeks(c.s + hs, c.k, c.t, c.r, c.v, OptionType::CALL).delta -
                                 greeks(c.s - hs, c.k, c.t, c.r, c.v, OptionType::CALL).delta) /
                                (2 * hs);
        check(near(call.gamma, fd_gamma, 1e-6 + 1e-4 * call.gamma), "gamma matches dDelta/dS");
        const double hv = 1e-5;
        const double fd_vega = (price_at(c.s, c.t, c.v + hv) - price_at(c.s, c.t, c.v - hv)) / (2 * hv) / 100.0;
        check(near(call.vega_per_pct, fd_vega, 1e-5 * std::max(1.0, call.vega_per_pct)),
              "vega matches dPrice/dVol per 1%");
        const double ht = 1e-6;
        const double fd_theta =
            -(price_at(c.s, c.t + ht, c.v) - price_at(c.s, c.t - ht, c.v)) / (2 * ht) / 365.0;
        check(near(call.theta_per_day, fd_theta, 1e-4 * std::max(1.0, std::fabs(call.theta_per_day))),
              "theta matches -dPrice/dT per calendar day");
    }
}

void test_black_scholes_edges()
{
    const OptionGreeks at_expiry_itm = greeks(22500, 22450, 0.0, 0.065, 0.135, OptionType::CALL);
    check(near(at_expiry_itm.price, 50.0, 1e-9) && at_expiry_itm.delta == 1.0 &&
              at_expiry_itm.gamma == 0.0 && at_expiry_itm.theta_per_day == 0.0 &&
              at_expiry_itm.vega_per_pct == 0.0,
          "at expiry: intrinsic, delta 1, no gamma, theta, or vega");
    const OptionGreeks at_expiry_otm_put = greeks(22500, 22450, 0.0, 0.065, 0.135, OptionType::PUT);
    check(at_expiry_otm_put.price == 0.0 && at_expiry_otm_put.delta == 0.0, "at expiry: OTM put is 0");
    const OptionGreeks atm_expiry = greeks(100, 100, 0.0, 0.05, 0.2, OptionType::PUT);
    check(atm_expiry.delta == -0.5 && atm_expiry.price == 0.0, "at expiry exactly ATM: put delta -0.5");
    const OptionGreeks zero_vol = greeks(100, 90, 0.5, 0.05, 0.0, OptionType::CALL);
    check(near(zero_vol.price, 100 - 90 * std::exp(-0.025), 1e-12) && zero_vol.delta == 1.0,
          "zero vol: discounted forward intrinsic");

    check(!black_scholes(OptionInputs{0, 100, 0.1, 0.05, 0.2, OptionType::CALL}), "refused: zero spot");
    check(!black_scholes(OptionInputs{100, -1, 0.1, 0.05, 0.2, OptionType::CALL}), "refused: negative strike");
    check(!black_scholes(OptionInputs{100, 100, -0.1, 0.05, 0.2, OptionType::CALL}), "refused: negative time");
    check(!black_scholes(OptionInputs{100, 100, 0.1, 0.05, -0.2, OptionType::CALL}), "refused: negative vol");
    check(!black_scholes(OptionInputs{NAN, 100, 0.1, 0.05, 0.2, OptionType::CALL}), "refused: NaN spot");
    check(!black_scholes(OptionInputs{100, 100, INFINITY, 0.05, 0.2, OptionType::CALL}), "refused: infinite time");

    check(near(normal_cdf(0.0), 0.5, 1e-15) && near(normal_cdf(1.959963984540054), 0.975, 1e-12),
          "normal cdf");
    check(near(normal_pdf(0.0), 0.3989422804014327, 1e-15), "normal pdf");
}

// ---------------------------------------------------------------------------
// Calendar
// ---------------------------------------------------------------------------

void test_calendar()
{
    // 15:30 IST on 2026-10-06 is 10:00 UTC.
    check(expiry_close_utc_seconds("2026-10-06") == std::optional<std::int64_t>{1791280800},
          "expiry close: 2026-10-06 15:30 IST");
    check(!expiry_close_utc_seconds("2026-02-30"), "expiry close: bad date refused");
    check(!expiry_close_utc_seconds("06-10-2026"), "expiry close: wrong form refused");

    const std::optional<double> t = years_to_expiry(monday_1330_ist, "2026-10-06");
    check(t && near(*t, 26.0 / 8760.0, 1e-15), "years to expiry: 26 hours / 8760");
    check(years_to_expiry(monday_1330_ist, "2026-10-05") == std::optional<double>{2.0 / 8760.0},
          "years to expiry: same day, 2 hours");
    check(years_to_expiry(monday_1330_ist + 3 * 3600, "2026-10-05") == std::optional<double>{0.0},
          "years to expiry: after 15:30 on expiry day is 0");
    check(years_to_expiry(monday_1330_ist, "2026-09-29") == std::optional<double>{0.0},
          "years to expiry: past expiry is 0");
    check(!years_to_expiry(monday_1330_ist, "bad"), "years to expiry: bad date");

    check(format_ist(monday_1330_ist) == "2026-10-05 13:30:00 IST", "IST format");
    check(format_ist(monday_1330_ist + 37800) == "2026-10-06 00:00:00 IST", "IST format: midnight");

    const std::int64_t monday_0000_ist = monday_1330_ist - 13 * 3600 - 30 * 60;
    const auto at = [&](int h, int m) { return monday_0000_ist + h * 3600 + m * 60; };
    check(market_status(at(8, 59)) == MarketStatus::CLOSED, "market: 08:59 closed");
    check(market_status(at(9, 0)) == MarketStatus::PRE_OPEN, "market: 09:00 pre-open");
    check(market_status(at(9, 15)) == MarketStatus::OPEN, "market: 09:15 open");
    check(market_status(at(15, 29)) == MarketStatus::OPEN, "market: 15:29 open");
    check(market_status(at(15, 30)) == MarketStatus::CLOSED, "market: 15:30 closed");
    check(market_status(monday_1330_ist - 86400) == MarketStatus::CLOSED, "market: Sunday closed");
    check(market_status(monday_1330_ist - 2 * 86400) == MarketStatus::CLOSED, "market: Saturday closed");
    check(market_status(monday_1330_ist + 4 * 86400) == MarketStatus::OPEN, "market: Friday open");

    check(atm_strike(22466.4, 50) == std::optional<double>{22450.0}, "ATM: 22466.4 -> 22450");
    check(atm_strike(22475.0, 50) == std::optional<double>{22500.0}, "ATM: half up");
    check(atm_strike(22474.99, 50) == std::optional<double>{22450.0}, "ATM: below half");
    check(!atm_strike(0, 50) && !atm_strike(22466.4, 0), "ATM: refused inputs");
}

// ---------------------------------------------------------------------------
// VaR, stress, portfolio, margin
// ---------------------------------------------------------------------------

std::optional<MappedInstrument> contract(std::uint64_t strike_rupees, OptionType type)
{
    return MappedInstrument{OptionContractKey{"NIFTY", "2026-10-06", strike_rupees * 100, type}, 1, 2, 65, 5};
}

RiskPosition position(std::int64_t qty)
{
    RiskPosition p;
    p.instrument_id = 1;
    p.symbol = "SYN";
    p.net_qty = qty;
    return p;
}

void test_var()
{
    check(near(delta_normal_var(100, 20000, 0.15, risk_z99), 43957.268210973125, 1e-6), "VaR 99%");
    check(near(delta_normal_var(100, 20000, 0.15, risk_z95), 31087.577905008937, 1e-6), "VaR 95%");
    check(delta_normal_var(-100, 20000, 0.15, risk_z99) == delta_normal_var(100, 20000, 0.15, risk_z99),
          "VaR uses |net delta|");
    check(delta_normal_var(0, 20000, 0.15, risk_z99) == 0.0, "VaR of a delta-flat book is 0");
}

void test_portfolio()
{
    const double spot = 22466.4;
    const RiskParameters p{0.065, 0.135};
    const double t = 26.0 / 8760.0;

    // Short straddle (65 x CE and PE at 22450) plus one unresolved open row
    // and one flat unresolved row.
    std::vector<PositionInput> in;
    in.push_back(PositionInput{position(-65), contract(22450, OptionType::CALL)});
    in.push_back(PositionInput{position(-65), contract(22450, OptionType::PUT)});
    RiskPosition flat = position(0);
    flat.realized = 150.0;
    in.push_back(PositionInput{flat, std::nullopt});
    in.push_back(PositionInput{position(25), std::nullopt});
    in[0].position.net_avg = 80.5;
    in[0].position.unrealized = 243.75;
    in[1].position.unrealized = -120.5;

    const PortfolioRisk r = compute_portfolio_risk(in, spot, monday_1330_ist, p);
    const OptionGreeks c = greeks(spot, 22450, t, p.rate, p.vol, OptionType::CALL);
    const OptionGreeks q = greeks(spot, 22450, t, p.rate, p.vol, OptionType::PUT);
    check(r.positions.size() == 4, "portfolio: one risk row per input");
    check(near(r.net_delta, -65 * (c.delta + q.delta), 1e-9), "portfolio: net delta = sum qty x delta");
    check(near(r.net_gamma, -65 * (c.gamma + q.gamma), 1e-12), "portfolio: net gamma");
    check(near(r.net_theta_per_day, -65 * (c.theta_per_day + q.theta_per_day), 1e-9),
          "portfolio: net theta (Rs/day)");
    check(near(r.net_vega_per_pct, -65 * (c.vega_per_pct + q.vega_per_pct), 1e-9),
          "portfolio: net vega (Rs per 1%)");
    check(r.net_gamma < 0 && r.net_theta_per_day > 0 && r.net_vega_per_pct < 0,
          "portfolio: short straddle is short gamma and vega, long theta");
    check(near(r.positions[0].delta, -65 * c.delta, 1e-9), "portfolio: row delta is qty x unit delta");
    check(near(r.var99, delta_normal_var(r.net_delta, spot, p.vol, risk_z99), 1e-9) &&
              near(r.var95, delta_normal_var(r.net_delta, spot, p.vol, risk_z95), 1e-9),
          "portfolio: VaR from the net delta");
    check(r.unresolved == 1 && !r.complete(), "portfolio: one open unresolved row, flat row not counted");
    check(r.lot_mismatch == 0, "portfolio: whole lots, no unit warning");
    check(near(r.realized_total, 150.0, 1e-12) && near(r.unrealized_total, 123.25, 1e-12),
          "portfolio: realized and unrealized totals");
    check(r.positions[0].implied_ltp && near(*r.positions[0].implied_ltp, 80.5 + 243.75 / -65.0, 1e-12),
          "portfolio: implied LTP = avg + unrealized / qty");
    check(!r.positions[1].implied_ltp, "portfolio: no implied LTP without an average");

    // Stress: the centre is 0; a short straddle loses on both wings and on a
    // volatility rise; the worst case is the largest loss in the grid.
    check(near(r.stress[1][2], 0.0, 1e-9), "stress: no shock, no P&L");
    check(r.stress[1][0] < 0 && r.stress[1][4] < 0, "stress: short straddle loses on +-2%");
    check(r.stress[2][2] < 0 && r.stress[0][2] > 0, "stress: loses on IV up, gains on IV down");
    double worst = 0.0;
    for (const auto& row : r.stress) {
        for (const double v : row) {
            worst = std::min(worst, v);
        }
    }
    check(near(r.worst_case_loss, -worst, 1e-9) && r.worst_case_loss > 0, "stress: worst case loss");
    // One cell by direct revaluation: spot -2%, IV +20%.
    const double s2 = spot * 0.98;
    const double v2 = p.vol * 1.2;
    const double expected = -65 * (greeks(s2, 22450, t, p.rate, v2, OptionType::CALL).price - c.price) +
                            -65 * (greeks(s2, 22450, t, p.rate, v2, OptionType::PUT).price - q.price);
    check(near(r.stress[2][0], expected, 1e-6), "stress: cell equals full revaluation");

    // A single long call: gains up, loses down.
    std::vector<PositionInput> long_call;
    long_call.push_back(PositionInput{position(65), contract(22600, OptionType::CALL)});
    const PortfolioRisk lc = compute_portfolio_risk(long_call, spot, monday_1330_ist, p);
    check(lc.net_delta > 0 && lc.stress[1][4] > 0 && lc.stress[1][0] < 0 && lc.complete(),
          "long call: positive delta, gains up, loses down");

    // A quantity that is not a whole number of lots (lots reported, not
    // units) is flagged.
    std::vector<PositionInput> lots;
    lots.push_back(PositionInput{position(-1), contract(22450, OptionType::CALL)});
    const PortfolioRisk lr = compute_portfolio_risk(lots, spot, monday_1330_ist, p);
    check(lr.lot_mismatch == 1, "portfolio: quantity of 1 with lot 65 flagged");

    // Empty book.
    const PortfolioRisk empty = compute_portfolio_risk({}, spot, monday_1330_ist, p);
    check(empty.net_delta == 0.0 && empty.var99 == 0.0 && empty.worst_case_loss == 0.0 && empty.complete(),
          "empty book: zero risk, complete");

    // Expired contract: delta by moneyness, no theta.
    std::vector<PositionInput> expired;
    RiskPosition e = position(-65);
    expired.push_back(PositionInput{e, MappedInstrument{OptionContractKey{"NIFTY", "2026-09-29", 2240000,
                                                                          OptionType::CALL},
                                                        1, 2, 65, 5}});
    const PortfolioRisk ex = compute_portfolio_risk(expired, spot, monday_1330_ist, p);
    check(near(ex.net_delta, -65.0, 1e-12) && ex.net_theta_per_day == 0.0, "expired ITM call: delta -65");
}

// A venue row as the broker sends it: open quantities and side averages, the
// MTM fields 0, and the net average naming the buy side only.
RiskPosition venue_row(std::int64_t buy_qty, double buy_avg, std::int64_t sell_qty, double sell_avg)
{
    RiskPosition p = position(buy_qty - sell_qty);
    p.buy_qty = buy_qty;
    p.sell_qty = sell_qty;
    p.buy_avg = buy_avg;
    p.sell_avg = sell_avg;
    p.net_avg = buy_avg;
    p.realized = 0.0;
    p.unrealized = 0.0;
    return p;
}

void test_pnl()
{
    // Short 65 sold at 94.70, model 90.00: entry is the sell average (not the
    // buy-side net average of 0), unrealized is estimated at the model price.
    const PositionPnl short_open = position_pnl(venue_row(0, 0.0, 65, 94.70), 90.0);
    check(short_open.entry && near(*short_open.entry, 94.70, 1e-12), "pnl: short entry is the sell average");
    check(short_open.unrealized && near(*short_open.unrealized, (90.0 - 94.70) * -65, 1e-9) &&
              short_open.unrealized_estimated,
          "pnl: short gains when the price falls (estimated at the model price)");
    check(short_open.realized && *short_open.realized == 0.0, "pnl: nothing matched, nothing realized");
    check(short_open.total() && near(*short_open.total(), 305.5, 1e-9), "pnl: total");
    check(!short_open.implied_ltp, "pnl: no implied LTP from a 0 broker figure");

    // Long 65 bought at 12.10, model 15.00.
    const PositionPnl long_open = position_pnl(venue_row(65, 12.10, 0, 0.0), 15.0);
    check(long_open.entry && near(*long_open.entry, 12.10, 1e-12) && long_open.unrealized &&
              near(*long_open.unrealized, (15.0 - 12.10) * 65, 1e-9),
          "pnl: long entry is the buy average");

    // Closed: bought 65 at 72.45, sold 65 at 80.10 -> realized +497.25.
    const PositionPnl closed = position_pnl(venue_row(65, 72.45, 65, 80.10), std::nullopt);
    check(closed.realized && near(*closed.realized, 65 * (80.10 - 72.45), 1e-9) && !closed.entry &&
              closed.unrealized && *closed.unrealized == 0.0 && !closed.unrealized_estimated,
          "pnl: closed position realized from the averages, nothing unrealized");
    // Partly closed short: sold 130 at 100, bought back 65 at 90.
    const PositionPnl partial = position_pnl(venue_row(65, 90.0, 130, 100.0), 95.0);
    check(partial.realized && near(*partial.realized, 650.0, 1e-9) && partial.entry &&
              near(*partial.entry, 100.0, 1e-12) && partial.unrealized &&
              near(*partial.unrealized, (95.0 - 100.0) * -65, 1e-9),
          "pnl: partly closed short: realized on the matched 65, unrealized on the rest");

    // A non-zero broker MTM is used as given (and gives an implied LTP).
    RiskPosition broker = venue_row(0, 0.0, 65, 94.70);
    broker.unrealized = 260.0;
    const PositionPnl from_broker = position_pnl(broker, 90.0);
    check(from_broker.unrealized == std::optional<double>{260.0} && !from_broker.unrealized_estimated &&
              from_broker.implied_ltp && near(*from_broker.implied_ltp, 94.70 - 4.0, 1e-9),
          "pnl: broker MTM preferred when not 0");
    // Without averages or quantities: the broker's realized figure.
    RiskPosition bare = position(0);
    bare.realized = 150.0;
    check(position_pnl(bare, std::nullopt).realized == std::optional<double>{150.0}, "pnl: broker realized fallback");
    // No model and a 0 broker figure: the 0 stays (no estimate).
    const PositionPnl no_model = position_pnl(venue_row(0, 0.0, 65, 94.70), std::nullopt);
    check(no_model.unrealized == std::optional<double>{0.0} && !no_model.unrealized_estimated,
          "pnl: no model, no estimate");
    check(!position_pnl(position(5), std::nullopt).total(), "pnl: nothing known, no total");

    // Portfolio totals: open short straddle plus one closed row.
    std::vector<PositionInput> in;
    in.push_back(PositionInput{venue_row(0, 0.0, 65, 94.70), contract(22450, OptionType::CALL)});
    in.push_back(PositionInput{venue_row(0, 0.0, 65, 60.25), contract(22450, OptionType::PUT)});
    in.push_back(PositionInput{venue_row(65, 72.45, 65, 80.10), contract(22600, OptionType::CALL)});
    const RiskParameters p{0.065, 0.135};
    const PortfolioRisk r = compute_portfolio_risk(in, 22466.4, monday_1330_ist, p);
    const double t = 26.0 / 8760.0;
    const double c = greeks(22466.4, 22450, t, p.rate, p.vol, OptionType::CALL).price;
    const double q = greeks(22466.4, 22450, t, p.rate, p.vol, OptionType::PUT).price;
    check(r.open_positions == 2 && r.closed_positions == 1, "pnl: open and closed counts");
    check(near(r.realized_total, 65 * (80.10 - 72.45), 1e-9), "pnl: realized total");
    check(near(r.unrealized_total, (c - 94.70) * -65 + (q - 60.25) * -65, 1e-6) && r.unrealized_estimated,
          "pnl: unrealized total (estimated)");
    check(near(r.total_pnl(), r.realized_total + r.unrealized_total, 1e-12), "pnl: total = realized + unrealized");
}

void test_margin()
{
    const auto at = [](double avail, double used) { return margin_utilization(MarginSnapshot{avail, used, {}}); };
    const MarginUtilization half = at(50000, 50000);
    check(half.pct && near(*half.pct, 50.0, 1e-12) && half.status == MarginStatus::NORMAL &&
              half.total && *half.total == 100000.0,
          "margin: 50% NORMAL, total = available + utilized");
    check(at(30001, 69999).status == MarginStatus::NORMAL, "margin: 69.999% NORMAL");
    check(at(30000, 70000).status == MarginStatus::WARNING, "margin: 70% WARNING");
    check(at(15000, 85000).status == MarginStatus::WARNING, "margin: 85% WARNING");
    check(at(14990, 85010).status == MarginStatus::CRITICAL, "margin: 85.01% CRITICAL");
    check(at(-1000, 101000).status == MarginStatus::CRITICAL, "margin: negative available is CRITICAL");
    check(at(0, 0).status == MarginStatus::UNKNOWN && !at(0, 0).pct, "margin: zero total UNKNOWN");
    check(at(1000, -5).status == MarginStatus::UNKNOWN, "margin: negative utilized UNKNOWN");
    check(classify_margin_pct(NAN) == MarginStatus::UNKNOWN, "margin: NaN UNKNOWN");
}

// ---------------------------------------------------------------------------
// Vocabulary and JSON readers
// ---------------------------------------------------------------------------

void test_vocabulary()
{
    const RiskVocabulary v = vocabulary();
    check(v.positions_array_path == std::vector<std::string>{"result", "rows"}, "vocabulary: positions path");
    check(v.utilized_paths.size() == 2 && v.collateral_path.has_value(), "vocabulary: two utilized paths");
    check(v.client_id_param == std::optional<std::string>{"cid"}, "vocabulary: client id parameter");
    check(v.positions_static_params.size() == 1 && v.balance_static_params.empty(),
          "vocabulary: static parameters");

    const auto refused = [](std::string_view key, std::string value, ConfigErrorKind kind) {
        MapConfigSource s;
        set_risk_vocabulary(s);
        s.set(std::string{key}, std::move(value));
        const auto r = load_risk_vocabulary(s);
        const auto* e = std::get_if<ConfigError>(&r);
        return e != nullptr && e->kind == kind && e->key == key;
    };
    check(refused(key_risk_field_symbol, "", ConfigErrorKind::MISSING), "vocabulary: empty name missing");
    check(refused(key_risk_field_symbol, "a-b", ConfigErrorKind::INVALID_VALUE), "vocabulary: bad name");
    check(refused(key_risk_field_symbol, "iid", ConfigErrorKind::INVALID_VALUE), "vocabulary: duplicate name");
    check(refused(key_risk_balance_available_path, "$", ConfigErrorKind::INVALID_VALUE),
          "vocabulary: balance root refused");
    check(refused(key_risk_balance_utilized_paths, "a,b,c,d,e", ConfigErrorKind::INVALID_VALUE),
          "vocabulary: more than four utilized paths");
    check(refused(key_risk_positions_static_params, "a:b,a:c", ConfigErrorKind::INVALID_VALUE),
          "vocabulary: duplicate static parameter");
    check(refused(key_risk_positions_static_params, "a=b", ConfigErrorKind::INVALID_VALUE),
          "vocabulary: malformed static parameter");
    MapConfigSource root;
    set_risk_vocabulary(root);
    root.set(std::string{key_risk_positions_array_path}, "$");
    const auto at_root = load_risk_vocabulary(root);
    check(std::holds_alternative<RiskVocabulary>(at_root) &&
              std::get<RiskVocabulary>(at_root).positions_array_path.empty(),
          "vocabulary: positions array may be the root");
}

void test_positions_parser()
{
    const RiskVocabulary v = vocabulary();
    const auto ok = parse_risk_positions(positions_body, v);
    const auto* rows = std::get_if<std::vector<RiskPosition>>(&ok);
    check(rows != nullptr && rows->size() == 4, "positions: four rows");
    if (rows != nullptr && rows->size() == 4) {
        const RiskPosition& a = (*rows)[0];
        check(a.instrument_id == 7770101 && a.symbol == "NIFTY06OCT22450CE" && a.segment == "NSEFO",
              "positions: id, symbol, segment from strings");
        check(a.net_qty == -65 && a.sell_qty == std::optional<std::int64_t>{65} &&
                  a.buy_qty == std::optional<std::int64_t>{0},
              "positions: quantities from strings");
        check(a.net_avg && near(*a.net_avg, 80.5, 1e-12) && a.unrealized && near(*a.unrealized, 243.75, 1e-12),
              "positions: prices from strings");
        const RiskPosition& b = (*rows)[1];
        check(b.instrument_id == 7770102 && b.net_qty == -65 && b.unrealized == std::optional<double>{-120.5},
              "positions: the same fields from JSON numbers");
        const RiskPosition& c = (*rows)[2];
        check(c.net_qty == 65 && !c.buy_qty && !c.sell_avg && !c.realized && !c.unrealized,
              "positions: absent and null optional fields are empty");
        check((*rows)[3].net_qty == 0 && (*rows)[3].realized == std::optional<double>{150.0},
              "positions: a flat row is kept with its realized P&L");
    }

    const auto empty = parse_risk_positions(R"({"result":{"rows":[]}})", v);
    check(std::holds_alternative<std::vector<RiskPosition>>(empty) &&
              std::get<std::vector<RiskPosition>>(empty).empty(),
          "positions: empty array");

    const auto fails = [&v](std::string_view body, RiskParseErrorKind kind,
                            std::optional<std::size_t> row = std::nullopt) {
        const auto r = parse_risk_positions(body, v);
        const auto* e = std::get_if<RiskParseError>(&r);
        return e != nullptr && e->kind == kind && e->row == row;
    };
    check(fails(R"({"result":{"rows":[{"nq":"1"}]}})", RiskParseErrorKind::NOT_FOUND, 0),
          "positions: missing instrument id");
    check(fails(R"({"result":{"rows":[{"iid":"1","nq":"1"},{"iid":"2"}]}})", RiskParseErrorKind::NOT_FOUND, 1),
          "positions: missing net quantity names the row");
    check(fails(R"({"result":{"rows":[{"iid":null,"nq":"1"}]}})", RiskParseErrorKind::NOT_FOUND, 0),
          "positions: null instrument id");
    check(fails(R"({"result":{"rows":[{"iid":"1","nq":"1.5"}]}})", RiskParseErrorKind::VALUE_INVALID, 0),
          "positions: fractional quantity");
    check(fails(R"({"result":{"rows":[{"iid":"-1","nq":"1"}]}})", RiskParseErrorKind::VALUE_INVALID, 0),
          "positions: negative instrument id");
    check(fails(R"({"result":{"rows":[{"iid":"99999999999","nq":"1"}]}})", RiskParseErrorKind::VALUE_INVALID, 0),
          "positions: instrument id out of range");
    check(fails(R"({"result":{"rows":[{"iid":"1","nq":"1","na":"12a"}]}})", RiskParseErrorKind::VALUE_INVALID, 0),
          "positions: optional price that is not a number");
    check(fails(R"({"result":{"rows":[{"iid":"1","nq":"1","na":"1e3"}]}})", RiskParseErrorKind::VALUE_INVALID, 0),
          "positions: exponent in a string refused");
    check(fails(R"({"result":{"rows":[{"iid":"1","nq":"1","na":true}]}})", RiskParseErrorKind::VALUE_INVALID, 0),
          "positions: boolean price refused");
    check(fails(R"({"result":{"rows":[{"iid":"1","nq":"1","sym":{}}]}})", RiskParseErrorKind::VALUE_INVALID, 0),
          "positions: object symbol refused");
    check(fails(R"({"result":{"rows":["x"]}})", RiskParseErrorKind::WRONG_TYPE, 0), "positions: non-object row");
    check(fails(R"({"result":{"rows":{}}})", RiskParseErrorKind::WRONG_TYPE), "positions: rows not an array");
    check(fails(R"({"result":{}})", RiskParseErrorKind::NOT_FOUND), "positions: array missing");
    check(fails(R"({"result":{"rows":[],}})", RiskParseErrorKind::MALFORMED), "positions: trailing comma");
    check(fails(R"({"result":{"rows":[]},"result":1})", RiskParseErrorKind::MALFORMED),
          "positions: duplicate member");
    check(fails(R"({"result":{"rows":[{"iid":"1","nq":"1"})", RiskParseErrorKind::MALFORMED), "positions: truncated");
    check(fails("", RiskParseErrorKind::MALFORMED), "positions: empty body");
    check(fails("{\"result\":{\"rows\":[{\"iid\":\"1\",\"nq\":\"1\",\"sym\":\"a\x01\"}]}}",
                RiskParseErrorKind::MALFORMED),
          "positions: control character in a string");
    check(fails("{\"result\":\"\xC0\xAF\"}", RiskParseErrorKind::MALFORMED), "positions: overlong UTF-8");
    std::string deep(40, '[');
    deep += std::string(40, ']');
    check(fails(deep, RiskParseErrorKind::TOO_DEEP), "positions: nesting too deep");
    std::string many = R"({"result":{"rows":[)";
    for (std::size_t i = 0; i <= max_risk_positions; ++i) {
        many += (i == 0 ? "" : ",");
        many += R"({"iid":1,"nq":1})";
    }
    many += "]}}";
    check(fails(many, RiskParseErrorKind::TOO_MANY), "positions: more than the row limit");
    check(fails(std::string(max_response_body_bytes + 1, ' '), RiskParseErrorKind::TOO_LARGE),
          "positions: body over the size limit");

    // Escapes decode; the symbol keeps its text.
    const auto escaped = parse_risk_positions(R"({"result":{"rows":[{"iid":1,"nq":1,"sym":"AB\/C"}]}})", v);
    check(std::holds_alternative<std::vector<RiskPosition>>(escaped) &&
              std::get<std::vector<RiskPosition>>(escaped)[0].symbol == "AB/C",
          "positions: escapes decoded");
}

void test_margin_parser()
{
    const RiskVocabulary v = vocabulary();
    const auto ok = parse_risk_margin(balance_body, v);
    const auto* m = std::get_if<MarginSnapshot>(&ok);
    check(m != nullptr && near(m->available, 60000.5, 1e-9) && near(m->utilized, 40000.25, 1e-9) &&
              m->collateral == std::optional<double>{5000.0},
          "margin: available, summed utilized, collateral");

    const auto no_collateral =
        parse_risk_margin(R"({"result":{"list":[{"lim":{"avail":1,"span":2,"expo":3}}]}})", v);
    check(std::holds_alternative<MarginSnapshot>(no_collateral) &&
              !std::get<MarginSnapshot>(no_collateral).collateral,
          "margin: collateral is optional in the body");

    const auto fails = [&v](std::string_view body, RiskParseErrorKind kind) {
        const auto r = parse_risk_margin(body, v);
        const auto* e = std::get_if<RiskParseError>(&r);
        return e != nullptr && e->kind == kind;
    };
    check(fails(R"({"result":{"list":[{"lim":{"span":2,"expo":3}}]}})", RiskParseErrorKind::NOT_FOUND),
          "margin: available missing");
    check(fails(R"({"result":{"list":[{"lim":{"avail":1,"span":2}}]}})", RiskParseErrorKind::NOT_FOUND),
          "margin: one utilized part missing");
    check(fails(R"({"result":{"list":[]}})", RiskParseErrorKind::NOT_FOUND), "margin: index past the array");
    check(fails(R"({"result":{"list":[{"lim":{"avail":"x","span":2,"expo":3}}]}})",
                RiskParseErrorKind::VALUE_INVALID),
          "margin: text that is not a number");
    check(fails(R"({"result":{"list":[{"lim":{"avail":[],"span":2,"expo":3}}]}})",
                RiskParseErrorKind::WRONG_TYPE),
          "margin: array where a number belongs");
    check(fails("{", RiskParseErrorKind::MALFORMED), "margin: malformed");
}

// ---------------------------------------------------------------------------
// Spot
// ---------------------------------------------------------------------------

void test_spot()
{
    const std::optional<SpotReading> r = parse_health_spot(health_body);
    check(r && near(r->spot, 22466.4, 1e-9) && r->running &&
              r->ltp_utc_ns == std::optional<std::int64_t>{1791187195000000000},
          "spot: price, status, timestamp");
    const auto stopped = parse_health_spot(R"({"status":"stopped","current_nifty_ltp":22466.4})");
    check(stopped && !stopped->running && !stopped->ltp_utc_ns, "spot: not running, no timestamp");
    check(!parse_health_spot(R"({"status":"running"})"), "spot: missing price");
    check(!parse_health_spot(R"({"status":"running","current_nifty_ltp":"22466.4"})"), "spot: price as text refused");
    check(!parse_health_spot(R"({"status":"running","current_nifty_ltp":0})"), "spot: zero price refused");
    check(!parse_health_spot(R"({"status":"running","current_nifty_ltp":-5})"), "spot: negative price refused");
    check(!parse_health_spot("not json"), "spot: malformed file");

    const std::int64_t now_ns = monday_1330_ist * 1000000000LL;
    const std::chrono::seconds max{30};
    check(classify_spot(r, std::chrono::seconds{2}, now_ns, max) == SpotStatus::FRESH, "spot: fresh");
    check(classify_spot(r, std::chrono::seconds{30}, now_ns, max) == SpotStatus::FRESH, "spot: 30 s is fresh");
    check(classify_spot(r, std::chrono::seconds{31}, now_ns, max) == SpotStatus::STALE_FILE,
          "spot: file older than 30 s is stale");
    check(classify_spot(r, std::chrono::seconds{2}, now_ns + 26000000000LL, max) == SpotStatus::STALE_PRICE,
          "spot: price older than 30 s is stale even when the file is fresh");
    check(classify_spot(r, std::chrono::seconds{2}, now_ns - 20000000000LL, max) == SpotStatus::STALE_PRICE,
          "spot: price from the future is not trusted");
    check(classify_spot(stopped, std::chrono::seconds{2}, now_ns, max) == SpotStatus::NOT_RUNNING,
          "spot: recorder not running");
    check(classify_spot(std::nullopt, std::chrono::seconds{2}, now_ns, max) == SpotStatus::UNAVAILABLE,
          "spot: no reading");
    check(classify_spot(r, std::nullopt, now_ns, max) == SpotStatus::UNAVAILABLE, "spot: no file age");
    check(classify_spot(stopped, std::chrono::seconds{2}, now_ns, max) != SpotStatus::FRESH,
          "spot: a stopped recorder is never fresh");
}

// ---------------------------------------------------------------------------
// Mapper lookup by execution id
// ---------------------------------------------------------------------------

void test_mapper_lookup()
{
    MapConfigSource s;
    set_master_formats(s);
    InstrumentMapper mapper{std::get<MasterFormat>(load_master_format(s, master_prefix_dhan)),
                            std::get<MasterFormat>(load_master_format(s, master_prefix_xts))};
    check(std::holds_alternative<std::size_t>(mapper.load_dhan_master(dhan_master)) &&
              std::holds_alternative<std::size_t>(mapper.load_xts_master(xts_master)),
          "mapper: masters load");
    const auto put = mapper.resolve_xts_id(7770102);
    check(put && put->key.type == OptionType::PUT && put->key.strike_paise == 2245000 &&
              put->key.expiry_date == "2026-10-06" && put->dhan_security_id == 102 && put->lot_size == 65,
          "mapper: execution id resolves strike, type, expiry, lot size");
    check(!mapper.resolve_xts_id(7779999), "mapper: unknown id does not resolve");

    // The same execution id on two contracts is ambiguous.
    InstrumentMapper twice{std::get<MasterFormat>(load_master_format(s, master_prefix_dhan)),
                           std::get<MasterFormat>(load_master_format(s, master_prefix_xts))};
    (void)twice.load_dhan_master(dhan_master);
    (void)twice.load_xts_master("InstId|Name|Series|Expiry|StrikePrice|OptionType|LotSize\n"
                                "7770101|NIFTY|OPT|2026-10-06|22450|CALL|65\n"
                                "7770101|NIFTY|OPT|2026-10-06|22450|PUT|65\n");
    check(!twice.resolve_xts_id(7770101), "mapper: an id on two contracts does not resolve");
    // Listed only in the execution master: no join, no contract.
    InstrumentMapper one_sided{std::get<MasterFormat>(load_master_format(s, master_prefix_dhan)),
                               std::get<MasterFormat>(load_master_format(s, master_prefix_xts))};
    (void)one_sided.load_xts_master(xts_master);
    check(!one_sided.resolve_xts_id(7770101), "mapper: no market-data row, no contract");
}

// ---------------------------------------------------------------------------
// Frame
// ---------------------------------------------------------------------------

DashboardView sample_view()
{
    DashboardView view;
    view.now_utc_seconds = monday_1330_ist;
    view.refresh = 7;
    view.spot_status = SpotStatus::FRESH;
    view.spot = 22466.4;
    view.ansi = false;
    RiskPosition p = position(-65);
    p.instrument_id = 7770101;
    p.symbol = "NIFTY06OCT22450CE";
    p.net_avg = 80.5;
    p.unrealized = 243.75;
    view.inputs.push_back(PositionInput{p, contract(22450, OptionType::CALL)});
    view.risk = compute_portfolio_risk(view.inputs, 22466.4, monday_1330_ist, view.parameters);
    view.margin = MarginSnapshot{60000, 40000, 5000};
    view.positions_status = RiskFetchStatus{true, std::nullopt, std::uint16_t{200}, milliseconds{25}, monday_1330_ist};
    view.margin_status = RiskFetchStatus{true, std::nullopt, std::uint16_t{200}, milliseconds{25}, monday_1330_ist};
    return view;
}

void test_frame()
{
    DashboardView view = sample_view();
    const std::string plain = render_dashboard(view);
    check(!contains(plain, "\x1b"), "frame: no escape sequence without ANSI");
    check(contains(plain, "2026-10-05 13:30:00 IST") && contains(plain, "refresh #7"), "frame: header time");
    check(contains(plain, "Market: OPEN") && contains(plain, "NIFTY spot: 22466.40 [FRESH]") &&
              contains(plain, "ATM: 22450") && contains(plain, "IV (assumed): 13.50%"),
          "frame: market, spot, ATM, IV");
    check(contains(plain, "NIFTY06OCT22450CE") && contains(plain, "22450.00") && contains(plain, "2026-10-06") &&
              contains(plain, "-65"),
          "frame: position row");
    check(contains(plain, "Margin for open positions (est.): Rs ") &&
              contains(plain, "Broker RMS as reported - Available: Rs 60000.00   Utilized: Rs 40000.00") &&
              contains(plain, "1-Day VaR 99%"),
          "frame: margin estimate, broker RMS, and VaR");
    check(contains(plain, "Stress P&L") && contains(plain, "+20% IV"), "frame: stress grid");
    check(!contains(plain, "7770101"), "frame: no instrument id");
    check(contains(plain, "no order capability"), "frame: read-only banner");

    // A payload cannot inject a terminal sequence.
    view.inputs[0].position.symbol = "EVIL\x1b[2J\x07";
    view.ansi = true;
    const std::string coloured = render_dashboard(view);
    check(!contains(coloured, "EVIL\x1b") && contains(coloured, "EVIL?[2J?"), "frame: control bytes replaced");

    // Stale spot: no analytics.
    view.ansi = false;
    view.spot_status = SpotStatus::STALE_FILE;
    view.risk.reset();
    const std::string stale = render_dashboard(view);
    check(contains(stale, "[STALE_FILE]") && contains(stale, "Not computed"), "frame: stale spot, no Greeks");

    // An empty book that was never fetched is not shown as flat.
    DashboardView never = sample_view();
    never.inputs.clear();
    never.risk.reset();
    never.positions_status = RiskFetchStatus{};
    check(contains(render_dashboard(never), "(no positions data yet)"), "frame: never fetched is not flat");
    never.positions_status.ok = true;
    never.positions_status.data_utc_seconds = monday_1330_ist;
    check(contains(render_dashboard(never), "(no open positions)\n"), "frame: fetched empty book");
    DashboardView units = sample_view();
    units.inputs[0].position.net_qty = -1;
    units.risk = compute_portfolio_risk(units.inputs, 22466.4, monday_1330_ist, units.parameters);
    check(contains(render_dashboard(units), "CHECK UNITS: 1"), "frame: unit warning shown");

    // Unresolved positions are flagged.
    view.inputs.push_back(PositionInput{position(10), std::nullopt});
    view.spot_status = SpotStatus::FRESH;
    view.risk = compute_portfolio_risk(view.inputs, 22466.4, monday_1330_ist, view.parameters);
    const std::string partial = render_dashboard(view);
    check(contains(partial, "UNRESOLVED") && contains(partial, "INCOMPLETE: 1"), "frame: unresolved flagged");

    // Critical margin and a failed fetch.
    view.margin = MarginSnapshot{10000, 90000, std::nullopt};
    view.margin_status = RiskFetchStatus{false,
                                         RiskFetchError{RiskFetchErrorKind::HTTP_STATUS_UNEXPECTED, std::uint16_t{401}, {}},
                                         std::uint16_t{401}, milliseconds{30}, monday_1330_ist - 10};
    const std::string critical = render_dashboard(view);
    check(contains(critical, "[CRITICAL]") && contains(critical, "ERROR HTTP_STATUS_UNEXPECTED") &&
              contains(critical, "http=401") && contains(critical, "10 s STALE"),
          "frame: critical margin and stale balance");
}

// ---------------------------------------------------------------------------
// Fetching
// ---------------------------------------------------------------------------

RiskPlan plan()
{
    RiskPlan p;
    p.session_target = std::string{base_uri} + std::string{session_path};
    p.positions_target = std::string{base_uri} + std::string{positions_path};
    p.balance_target = std::string{base_uri} + std::string{balance_path};
    MapConfigSource s;
    set_session_vocabulary(s);
    s.set(std::string{key_drill_orders_array_path}, "$");
    p.session_vocabulary = std::get<DrillRestVocabulary>(load_drill_rest_vocabulary(s));
    p.vocabulary = vocabulary();
    return p;
}

void test_fetch()
{
    FakeClock clock;
    FakeRest rest{clock};
    const RiskPlan pl = plan();

    rest.respond(200, session_body());
    auto login = RiskDashboard::login(pl, rest, rest_credentials(), clock);
    check(std::holds_alternative<Credential>(login.value) && login.latency == milliseconds{25},
          "fetch: login takes the token");
    check(rest.requests.size() == 1 && rest.requests[0].method == HttpMethod::POST &&
              rest.requests[0].body == R"({"fa":"SYNAPPK1","fs":"SYNSECR2"})",
          "fetch: login is one POST with the injected names");
    if (!std::holds_alternative<Credential>(login.value)) {
        return;
    }
    const Credential& token = std::get<Credential>(login.value);

    rest.respond(200, std::string{positions_body});
    const auto positions = RiskDashboard::fetch_positions(pl, rest, token, clock);
    check(std::holds_alternative<std::vector<RiskPosition>>(positions.value), "fetch: positions read");
    const HttpRequest& get = rest.requests.back();
    check(get.method == HttpMethod::GET && get.body.empty() && get.operation == risk_operation_positions &&
              get.headers.size() == 1 && get.headers[0].name == "X-Synth-Auth" &&
              get.headers[0].value == session_value,
          "fetch: positions is a GET with the token header and no body");

    rest.respond(503, "{}");
    const auto unavailable = RiskDashboard::fetch_margin(pl, rest, token, clock);
    const auto* e = std::get_if<RiskFetchError>(&unavailable.value);
    check(e != nullptr && e->kind == RiskFetchErrorKind::HTTP_STATUS_UNEXPECTED && e->http_status == 503,
          "fetch: unexpected status");
    rest.respond(200, "[]");
    const auto wrong = RiskDashboard::fetch_margin(pl, rest, token, clock);
    const auto* w = std::get_if<RiskFetchError>(&wrong.value);
    check(w != nullptr && w->kind == RiskFetchErrorKind::BODY_INVALID && w->parse &&
              w->parse->kind == RiskParseErrorKind::NOT_FOUND,
          "fetch: unreadable body");
    rest.fail(TransportFailure::NOT_SENT);
    const auto not_sent = RiskDashboard::fetch_positions(pl, rest, token, clock);
    check(std::get_if<RiskFetchError>(&not_sent.value) != nullptr &&
              std::get<RiskFetchError>(not_sent.value).kind == RiskFetchErrorKind::TRANSPORT_NOT_SENT,
          "fetch: not sent");
    const auto unknown = RiskDashboard::fetch_positions(pl, rest, token, clock);
    check(std::get_if<RiskFetchError>(&unknown.value) != nullptr &&
              std::get<RiskFetchError>(unknown.value).kind == RiskFetchErrorKind::TRANSPORT_OUTCOME_UNKNOWN,
          "fetch: outcome unknown");

    rest.respond(401, "{}");
    const auto denied = RiskDashboard::login(pl, rest, rest_credentials(), clock);
    check(std::get_if<RiskFetchError>(&denied.value) != nullptr &&
              std::get<RiskFetchError>(denied.value).http_status == std::optional<std::uint16_t>{std::uint16_t{401}},
          "fetch: login refused");
    rest.respond(200, R"({"result":{}})");
    const auto no_token = RiskDashboard::login(pl, rest, rest_credentials(), clock);
    const auto* nt = std::get_if<RiskFetchError>(&no_token.value);
    check(nt != nullptr && nt->kind == RiskFetchErrorKind::BODY_INVALID && nt->parse &&
              nt->parse->kind == RiskParseErrorKind::NOT_FOUND,
          "fetch: login without a token");
}

void test_compose_target()
{
    MapConfigSource s;
    lt_test::set_recommended_limits(s);
    s.set(std::string{key_rest_base_uri}, std::string{base_uri});
    const RestConfig config = std::get<RestConfig>(load_rest_config(s));
    const std::vector<std::pair<std::string, std::string>> params{{"view", "NetSyn"}};
    const auto t = compose_risk_target(config, base_uri, positions_path, params, std::string{"cid"},
                                       std::string{dealer});
    check(t == std::optional<std::string>{"https://api.example.com/v1/s/pos?view=NetSyn&cid=DLR01A"},
          "target: static parameters, then the client id");
    check(compose_risk_target(config, base_uri, balance_path, {}, std::nullopt, std::nullopt) ==
              std::optional<std::string>{"https://api.example.com/v1/s/bal"},
          "target: no parameters");
    check(!compose_risk_target(config, base_uri, balance_path, {}, std::nullopt, std::string{dealer}),
          "target: client id without its parameter refused");
    check(!compose_risk_target(config, base_uri, balance_path, {}, std::string{"cid"}, std::string{"a b"}),
          "target: bad client id refused");
    check(!compose_risk_target(config, "https://other.example.net/v1", balance_path, {}, std::nullopt,
                               std::nullopt),
          "target: another origin refused");
}

// ---------------------------------------------------------------------------
// Command line and driver
// ---------------------------------------------------------------------------

bool refused_with(const std::vector<std::string>& args, DrillArgError kind, std::string_view flag = {})
{
    const std::vector<std::string_view> views = view_of(args);
    const auto r = parse_risk_arguments(views);
    const auto* f = std::get_if<DrillArgFailure>(&r);
    return f != nullptr && f->kind == kind && (flag.empty() || f->flag == flag);
}

std::vector<std::string> with(std::vector<std::string> args, std::string extra)
{
    args.push_back(std::move(extra));
    return args;
}

std::vector<std::string> without(std::vector<std::string> args, std::string_view prefix)
{
    std::erase_if(args, [prefix](const std::string& a) { return a.starts_with(prefix); });
    return args;
}

void test_arguments()
{
    const std::vector<std::string> args = full_args();
    const std::vector<std::string_view> views = view_of(args);
    const auto parsed = parse_risk_arguments(views);
    const auto* o = std::get_if<RiskOptions>(&parsed);
    check(o != nullptr, "args: full command line accepted");
    if (o != nullptr) {
        check(o->execute && !o->ansi && o->max_refreshes == std::optional<std::uint64_t>{2} &&
                  o->refresh_seconds == default_refresh_seconds && o->parameters.vol == risk_default_iv &&
                  o->parameters.rate == risk_default_rate && o->spot_max_age == std::chrono::seconds{30},
              "args: defaults");
        check(!check_risk_guard(*o), "args: guard passes");
    }
    const auto tuned = parse_risk_arguments(view_of(with(with(with(args, "--iv=0.18"), "--rate=0.07"),
                                                         "--refresh-seconds=5")));
    const auto* t = std::get_if<RiskOptions>(&tuned);
    check(t != nullptr && t->parameters.vol == 0.18 && t->parameters.rate == 0.07 && t->refresh_seconds == 5,
          "args: IV, rate, refresh");

    // No order operation exists on this command line.
    for (const std::string_view order_flag : {"--place-path=/x", "--cancel-path=/x", "--orders-path=/x",
                                               "--execute-canary", "--execute-strategy", "--limit-price=1"}) {
        check(refused_with(with(args, std::string{order_flag}), DrillArgError::UNKNOWN_ARGUMENT),
              "args: order flag is unknown");
    }
    check(refused_with(with(args, "--iv=0.001"), DrillArgError::INVALID_VALUE, flag_iv), "args: IV too low");
    check(refused_with(with(args, "--iv=13.5"), DrillArgError::INVALID_VALUE, flag_iv), "args: IV as percent refused");
    check(refused_with(with(args, "--rate=0.5"), DrillArgError::INVALID_VALUE, flag_rate), "args: rate too high");
    check(refused_with(with(args, "--refresh-seconds=0"), DrillArgError::INVALID_VALUE, flag_refresh_seconds),
          "args: refresh 0 refused");
    check(refused_with(with(args, "--refresh-seconds=61"), DrillArgError::INVALID_VALUE, flag_refresh_seconds),
          "args: refresh 61 refused");
    check(refused_with(with(args, "--spot-max-age-s=0"), DrillArgError::INVALID_VALUE, flag_spot_max_age_s),
          "args: spot age 0 refused");
    check(refused_with(with(args, "--strike-step=0"), DrillArgError::INVALID_VALUE, flag_strike_step),
          "args: strike step 0 refused");
    check(refused_with(with(without(args, "--dealer-client-id"), "--dealer-client-id=a b"),
                       DrillArgError::INVALID_VALUE, flag_dealer_client_id),
          "args: bad client id");
    check(refused_with(with(args, "--balance-client-id=a b"), DrillArgError::INVALID_VALUE, flag_balance_client_id),
          "args: bad balance client id");
    check(refused_with(with(with(args, "--balance-client-id=X1"), "--balance-client-id=X2"),
                       DrillArgError::DUPLICATE, flag_balance_client_id),
          "args: duplicate balance client id");
    check(refused_with(with(without(args, "--rest-base-uri"), "--rest-base-uri=http://api.example.com/v1"),
                       DrillArgError::INVALID_VALUE, flag_rest_base_uri),
          "args: plain http refused");
    check(refused_with(with(without(args, "--positions-path"), "--positions-path=/p?x=1"),
                       DrillArgError::INVALID_VALUE, flag_positions_path),
          "args: query in a path refused (static parameters are injected)");
    check(refused_with(with(args, "--no-ansi"), DrillArgError::DUPLICATE, flag_no_ansi), "args: duplicate flag");
    check(refused_with(with(args, "--execute-dashboard=1"), DrillArgError::MALFORMED, flag_execute_dashboard),
          "args: value on the execute flag");
    check(refused_with(with(args, "--LT_REST_BASE_URI=https://api.example.com"), DrillArgError::UNKNOWN_ARGUMENT),
          "args: base URI only through its flag");
    check(refused_with(without(args, "--spot-file"), DrillArgError::INCOMPLETE, flag_spot_file),
          "args: spot file required");
    check(refused_with(without(args, "--balance-path"), DrillArgError::INCOMPLETE, flag_balance_path),
          "args: balance path required");
    check(refused_with(without(args, "--xts-master"), DrillArgError::INCOMPLETE, flag_xts_master),
          "args: execution master required");
    check(refused_with(with(args, "positional"), DrillArgError::UNKNOWN_ARGUMENT), "args: positional refused");
}

void test_driver_guard()
{
    FakeEnvironment env;
    check(run_cli(env, without(full_args(), "--execute-dashboard")) == risk_exit_refused &&
              env.touches() == 0 && env.rest.requests.empty(),
          "driver: no execute flag, nothing read or sent");
    FakeEnvironment env2;
    check(run_cli(env2, without(full_args(), "--auth-id")) == risk_exit_refused && env2.touches() == 0,
          "driver: no auth id, nothing read or sent");
    check(contains(env2.all_output(), "guard=AUTH_ID_MISSING"), "driver: guard refusal named");
    FakeEnvironment env3;
    check(run_cli(env3, with(full_args(), "--place-path=/x")) == risk_exit_refused && env3.touches() == 0,
          "driver: an order flag is refused before anything is read");
}

void test_driver_run()
{
    FakeEnvironment env;
    env.rest.respond(200, session_body());
    queue_good_refresh(env.rest);
    queue_good_refresh(env.rest);
    const int code = run_cli(env, full_args());
    check(code == risk_exit_stopped, "driver: two refreshes then stop");
    check(env.frames.size() == 2, "driver: one frame per refresh");
    check(env.credential_reads == 1 && env.transports == 1, "driver: one credential read, one transport");

    // Exactly one session POST, then GETs only; no request carries an order.
    const std::vector<HttpRequest>& rq = env.rest.requests;
    check(rq.size() == 5, "driver: 1 + 2 x 2 requests");
    bool only_gets = rq.size() == 5 && rq[0].method == HttpMethod::POST && rq[0].operation == risk_operation_session;
    for (std::size_t i = 1; i < rq.size(); ++i) {
        only_gets = only_gets && rq[i].method == HttpMethod::GET && rq[i].body.empty();
    }
    check(only_gets, "driver: session POST, then GETs with no body");
    if (rq.size() == 5) {
        check(rq[0].target == "https://api.example.com/v1/s/login", "driver: session target");
        check(rq[1].target == "https://api.example.com/v1/s/pos?view=NetSyn&cid=DLR01A" &&
                  rq[1].operation == risk_operation_positions,
              "driver: positions target with static and client parameters");
        check(rq[2].target == "https://api.example.com/v1/s/bal?cid=DLR01A" &&
                  rq[2].operation == risk_operation_balance,
              "driver: balance target with the client parameter");
    }
    check(env.waits.size() == 1 && env.waits[0] == milliseconds{2000 - 50},
          "driver: waits out the rest of the refresh period");

    if (!env.frames.empty()) {
        const std::string& f = env.frames.back();
        check(contains(f, "Positions: OK http=200") && contains(f, "Balance: OK http=200"), "driver: fetch status");
        check(contains(f, "NIFTY06OCT22450CE") && contains(f, "NIFTY06OCT22450PE") &&
                  contains(f, "NIFTY06OCT22600CE"),
              "driver: resolved rows shown");
        check(contains(f, "Net Delta:") && contains(f, "1-Day VaR 95%") &&
                  contains(f, "Margin for open positions (est.): Rs ") && contains(f, "Utilized: Rs 40000.25"),
              "driver: Greeks, VaR, margin");
        check(!contains(f, "INCOMPLETE"), "driver: the flat unknown row does not make the book incomplete");
    }
    const std::string all = env.all_output();
    for (const std::string_view secret : {cred_a, cred_b, session_value, gate_id, dealer,
                                          std::string_view{"api.example.com"}, std::string_view{"7770101"},
                                          std::string_view{"/s/pos"}}) {
        check(!contains(all, secret), "driver: output holds no credential, token, id, host, or path");
    }
}

void test_driver_stale_and_stop()
{
    FakeEnvironment env;
    env.rest.respond(200, session_body());
    queue_good_refresh(env.rest);
    env.rest.respond(500, "{}");  // Positions fail on the second refresh.
    env.rest.fail(TransportFailure::OUTCOME_UNKNOWN);
    env.rest.respond(200, std::string{positions_body});
    env.rest.respond(200, std::string{balance_body});
    std::vector<std::string> args = without(full_args(), "--max-refreshes");
    args.push_back("--max-refreshes=3");
    check(run_cli(env, args) == risk_exit_stopped && env.frames.size() == 3, "stale: three refreshes");
    if (env.frames.size() == 3) {
        check(contains(env.frames[1], "Positions: ERROR HTTP_STATUS_UNEXPECTED") &&
                  contains(env.frames[1], "http=500") && contains(env.frames[1], "s STALE") &&
                  contains(env.frames[1], "NIFTY06OCT22450CE"),
              "stale: last positions kept and marked STALE");
        check(contains(env.frames[1], "Balance: ERROR TRANSPORT_OUTCOME_UNKNOWN") &&
                  contains(env.frames[1], "Utilized: Rs 40000.25"),
              "stale: last margin kept");
        check(contains(env.frames[2], "Positions: OK"), "stale: recovers on the next refresh");
    }
    check(env.rest.requests.size() == 7, "stale: no session retry after a failed fetch");

    // The operator stops the loop.
    FakeEnvironment stop;
    stop.rest.respond(200, session_body());
    queue_good_refresh(stop.rest);
    stop.stop_after_waits = 1;
    check(run_cli(stop, without(full_args(), "--max-refreshes")) == risk_exit_stopped &&
              stop.frames.size() == 1,
          "stop: q or Ctrl+C ends the loop");

    // Stale spot: positions shown, no analytics.
    FakeEnvironment old;
    old.spot = SpotFile{std::string{health_body}, std::chrono::seconds{45}};
    old.rest.respond(200, session_body());
    queue_good_refresh(old.rest);
    queue_good_refresh(old.rest);
    check(run_cli(old, full_args()) == risk_exit_stopped && !old.frames.empty() &&
              contains(old.frames.back(), "[STALE_FILE]") && contains(old.frames.back(), "Not computed") &&
              !contains(old.frames.back(), "Net Delta:"),
          "stale spot: no Greeks or VaR");
    FakeEnvironment missing;
    missing.spot.reset();
    missing.rest.respond(200, session_body());
    queue_good_refresh(missing.rest);
    queue_good_refresh(missing.rest);
    check(run_cli(missing, full_args()) == risk_exit_stopped && !missing.frames.empty() &&
              contains(missing.frames.back(), "[UNAVAILABLE]"),
          "missing spot file: UNAVAILABLE");
}

void test_driver_failures()
{
    FakeEnvironment login;
    login.rest.respond(401, "{}");
    check(run_cli(login, full_args()) == risk_exit_session_failed && login.rest.requests.size() == 1 &&
              login.frames.empty(),
          "driver: failed login, nothing else sent");
    check(contains(login.all_output(), "risk session result=FAIL error=HTTP_STATUS_UNEXPECTED") &&
              contains(login.all_output(), "http_status=401"),
          "driver: login failure reported");

    FakeEnvironment no_param;
    no_param.config = full_environment();
    MapConfigSource cfg;
    lt_test::set_recommended_limits(cfg);
    set_session_vocabulary(cfg);
    set_master_formats(cfg);
    MapConfigSource risk;
    set_risk_vocabulary(risk);
    for (const std::string_view key :
         {key_risk_positions_array_path, key_risk_field_instrument_id, key_risk_field_symbol,
          key_risk_field_segment, key_risk_field_buy_qty, key_risk_field_sell_qty, key_risk_field_net_qty,
          key_risk_field_buy_avg, key_risk_field_sell_avg, key_risk_field_net_avg, key_risk_field_realized,
          key_risk_field_unrealized, key_risk_balance_available_path, key_risk_balance_utilized_paths}) {
        cfg.set(std::string{key}, *risk.get(key));
    }
    no_param.config = cfg;
    check(run_cli(no_param, full_args()) == risk_exit_setup_failed && no_param.credential_reads == 0 &&
              contains(no_param.all_output(), "key=LT_RISK_CLIENT_ID_PARAM"),
          "driver: dealer id without its parameter, no credential read");

    FakeEnvironment missing_key;
    missing_key.config = full_environment();
    MapConfigSource partial;
    lt_test::set_recommended_limits(partial);
    set_master_formats(partial);
    set_session_vocabulary(partial);
    missing_key.config = partial;
    check(run_cli(missing_key, full_args()) == risk_exit_setup_failed && missing_key.credential_reads == 0 &&
              missing_key.transports == 0,
          "driver: missing vocabulary, no credential read or transport");

    FakeEnvironment no_master;
    no_master.files.erase("xts.txt");
    check(run_cli(no_master, full_args()) == risk_exit_setup_failed && no_master.credential_reads == 0 &&
              contains(no_master.all_output(), "file_error=NOT_FOUND master=XTS"),
          "driver: missing master, no credential read");

    FakeEnvironment bad_master;
    bad_master.files["dhan.csv"] = "ID,SYMBOL,TYPE,EXPIRY,STRIKE,OPT,LOT\n101,NIFTY,OPTIDX,bad,22450,CE,65\n";
    check(run_cli(bad_master, full_args()) == risk_exit_setup_failed && bad_master.credential_reads == 0,
          "driver: unreadable master row, no credential read");

    FakeEnvironment creds;
    creds.credential_failure = DrillCredentialFailure{DrillCredentialError::MISSING, "RISK_REST_APP_KEY"};
    check(run_cli(creds, full_args()) == risk_exit_setup_failed && creds.transports == 0 &&
              contains(creds.all_output(), "credential_error=MISSING variable=RISK_REST_APP_KEY"),
          "driver: missing credential, no transport");
}

// ---------------------------------------------------------------------------
// HTML page
// ---------------------------------------------------------------------------

void test_html()
{
    DashboardView view = sample_view();
    const std::string page = render_dashboard_html(view, 2);
    check(page.starts_with("<!doctype html>") && contains(page, "</html>"), "html: a whole document");
    check(contains(page, "<meta http-equiv=\"refresh\" content=\"2\">"), "html: reloads every refresh");
    check(contains(page, "Content-Security-Policy") && contains(page, "default-src 'none'"),
          "html: CSP forbids every load");
    check(!contains(page, "<script") && !contains(page, "<link") && !contains(page, "<img") &&
              !contains(page, "://"),
          "html: no script, link, image, or URI");
    check(contains(page, "Live Risk Surveillance") && contains(page, "READ-ONLY") &&
              contains(page, "2026-10-05 13:30:00 IST") && contains(page, "refresh #7"),
          "html: header");
    check(contains(page, "NIFTY06OCT22450CE") && contains(page, "Net Delta") && contains(page, "1-Day VaR 99%") &&
              contains(page, "Margin used") && contains(page, "Stress P&amp;L"),
          "html: positions, Greeks, VaR, margin, stress");
    check(!contains(page, "Margin required") && !contains(page, "SPAN (est.)") &&
              contains(page, "of the broker&#39;s available") &&
              contains(page, "Margin (broker RMS, as reported)") && contains(page, "width:"),
          "html: broker margin only (no estimate), gauge");
    check(contains(page, "background:rgba("), "html: stress cells coloured");
    check(contains(page, "Rs 60,000") && contains(page, "Rs 40,000") && contains(page, "Rs 5,000"),
          "html: rupees with digit grouping");
    DashboardView big = sample_view();
    big.margin = MarginSnapshot{18250000.4, 417500, 999};
    const std::string grouped = render_dashboard_html(big, 2);
    check(contains(grouped, "Rs 1,82,50,000") && contains(grouped, "Rs 4,17,500") && contains(grouped, "Rs 999<"),
          "html: Indian grouping (3, then 2s)");
    big.margin = MarginSnapshot{-1500, 1000, std::nullopt};
    check(contains(render_dashboard_html(big, 2), "-Rs 1,500"), "html: negative rupees");
    check(!contains(page, "7770101"), "html: no instrument id");
    check(!contains(page, "Dashboard stopped") && !contains(page, "banner b-bad"), "html: no alarm on a good view");

    // Venue text is escaped: a payload cannot add markup or script.
    view.inputs[0].position.symbol = "<script>x()</script>&\"'\x1b";
    const std::string hostile = render_dashboard_html(view, 2);
    check(!contains(hostile, "<script") && contains(hostile, "&lt;script&gt;x()&lt;/script&gt;&amp;&quot;&#39;?"),
          "html: symbol escaped");

    // Refresh is clamped to the allowed range.
    check(contains(render_dashboard_html(view, 0), "content=\"1\">"), "html: refresh clamped up");
    check(contains(render_dashboard_html(view, 999), "content=\"60\">"), "html: refresh clamped down");

    // The stopped page no longer reloads.
    view.stopped = true;
    const std::string stopped = render_dashboard_html(view, 2);
    check(!contains(stopped, "http-equiv=\"refresh\"") && contains(stopped, "Dashboard stopped"),
          "html: stopped page does not reload");

    // Alarms.
    DashboardView bad = sample_view();
    bad.spot_status = SpotStatus::STALE_PRICE;
    bad.risk.reset();
    bad.margin = MarginSnapshot{10000, 90000, std::nullopt};
    bad.positions_status = RiskFetchStatus{false, RiskFetchError{RiskFetchErrorKind::TRANSPORT_OUTCOME_UNKNOWN, {}, {}},
                                           std::nullopt, milliseconds{500}, monday_1330_ist - 6};
    const std::string alarm = render_dashboard_html(bad, 2);
    check(contains(alarm, "Spot is STALE_PRICE") && contains(alarm, "A fetch failed") &&
              contains(alarm, "spot not FRESH") && contains(alarm, "ERROR TRANSPORT_OUTCOME_UNKNOWN") &&
              contains(alarm, "STALE</span>") && !contains(alarm, "Net Delta") && contains(alarm, "Total P&amp;L"),
          "html: stale spot, failed fetch, margin n/a, P&L still shown");
    DashboardView never = sample_view();
    never.inputs.clear();
    never.risk.reset();
    never.positions_status = RiskFetchStatus{};
    check(contains(render_dashboard_html(never, 2), "No positions data yet."), "html: never fetched is not flat");
    DashboardView partial = sample_view();
    partial.inputs.push_back(PositionInput{position(10), std::nullopt});
    partial.risk = compute_portfolio_risk(partial.inputs, 22466.4, monday_1330_ist, partial.parameters);
    const std::string incomplete = render_dashboard_html(partial, 2);
    check(contains(incomplete, "INCOMPLETE: 1") && contains(incomplete, "UNRESOLVED"), "html: unresolved flagged");

    // Open and closed positions are shown apart, with P&L.
    DashboardView book = sample_view();
    book.inputs.clear();
    RiskPosition open_leg = venue_row(0, 0.0, 65, 94.70);
    open_leg.symbol = "OPENLEG22450CE";
    RiskPosition closed_leg = venue_row(65, 72.45, 65, 80.10);
    closed_leg.symbol = "CLOSEDLEG22200PE";
    book.inputs.push_back(PositionInput{open_leg, contract(22450, OptionType::CALL)});
    book.inputs.push_back(PositionInput{closed_leg, contract(22450, OptionType::PUT)});
    book.risk = compute_portfolio_risk(book.inputs, 22466.4, monday_1330_ist, book.parameters);
    const std::string split = render_dashboard_html(book, 2);
    const std::size_t open_at = split.find("Open positions (net qty");
    const std::size_t closed_at = split.find("Closed today (net qty 0, no margin)");
    const std::size_t open_row = split.find("OPENLEG22450CE");
    const std::size_t closed_row = split.find("CLOSEDLEG22200PE");
    check(open_at != std::string::npos && closed_at != std::string::npos && open_at < open_row &&
              open_row < closed_at && closed_at < closed_row,
          "html: open leg in the open table, closed leg only in the closed table");
    check(contains(split, "94.70") && contains(split, "+497.25") && contains(split, "Closed positions total") &&
              contains(split, "Open positions total"),
          "html: entry price, realized P&L, and section totals");
    check(contains(split, "Total P&amp;L") && contains(split, "Rs, est. at model IV") && contains(split, "1 / 1"),
          "html: total P&L card, estimate marked, open/closed count");
    const std::string console = render_dashboard(book);
    check(contains(console, "OPENLEG22450CE") && !contains(console, "CLOSEDLEG22200PE") &&
              contains(console, "Closed today (net qty 0, no margin): 1 position(s), realized P&L Rs +497.25") &&
              contains(console, "Total P&L: Rs"),
          "console: closed rows summarized, open rows listed, total P&L");
}

// ---------------------------------------------------------------------------
// Live prices, market P&L, margin details, field listing
// ---------------------------------------------------------------------------

void test_feed_price()
{
    const auto p = read_feed_price(ticker_packet(2, 101, 90.05F));
    check(p && p->exchange_segment == 2 && p->security_id == 101 && near(p->last_price, 90.05, 1e-9),
          "feed: ticker price read and rounded to the paisa");
    std::vector<std::uint8_t> quote = ticker_packet(2, 102, 70.0F);
    quote[0] = 4;
    quote.resize(50, 0);
    check(read_feed_price(quote).has_value(), "feed: quote packet");
    std::vector<std::uint8_t> full = ticker_packet(2, 103, 15.0F);
    full[0] = 8;
    check(!read_feed_price(full), "feed: full packet shorter than its size refused");
    full.resize(162, 0);
    check(read_feed_price(full).has_value(), "feed: full packet");
    std::vector<std::uint8_t> other = ticker_packet(2, 101, 90.0F);
    other[0] = 50;
    check(!read_feed_price(other), "feed: disconnect and other codes carry no price");
    check(!read_feed_price(std::vector<std::uint8_t>(10, 0)), "feed: short packet");
    check(!read_feed_price(ticker_packet(2, 101, 0.0F)) && !read_feed_price(ticker_packet(2, 101, -1.0F)) &&
              !read_feed_price(ticker_packet(2, 101, NAN)) && !read_feed_price(ticker_packet(2, 101, INFINITY)),
          "feed: zero, negative, NaN, infinite price refused");
    check(!read_feed_price(ticker_packet(2, -5, 10.0F)), "feed: negative security id refused");

    // The market price wins over the broker and the model.
    RiskPosition p1 = venue_row(0, 0.0, 65, 80.50);
    p1.unrealized = 100.0;
    const PositionPnl m = position_pnl(p1, 85.0, 90.0);
    check(m.source == PnlSource::MARKET && m.unrealized && near(*m.unrealized, (90.0 - 80.50) * -65, 1e-9) &&
              m.implied_ltp == std::optional<double>{90.0} && !m.unrealized_estimated,
          "pnl: market price used first");
    check(position_pnl(p1, 85.0).source == PnlSource::BROKER, "pnl: broker without a market price");
    check(position_pnl(venue_row(0, 0.0, 65, 80.50), 85.0).source == PnlSource::MODEL, "pnl: model last");
    check(position_pnl(venue_row(65, 10.0, 65, 12.0), 85.0, 90.0).unrealized == std::optional<double>{0.0},
          "pnl: a closed position has no unrealized P&L even with a price");
}

void test_margin_details_and_fields()
{
    MapConfigSource s;
    set_risk_vocabulary(s);
    s.set(std::string{key_risk_balance_detail_paths}, "SPAN:result.list.0.lim.span,Exposure:result.list.0.lim.expo,"
                                                      "Missing:result.list.0.lim.none");
    const auto v = load_risk_vocabulary(s);
    check(std::holds_alternative<RiskVocabulary>(v) && std::get<RiskVocabulary>(v).detail_paths.size() == 3,
          "details: three labelled paths");
    if (const auto* vocab = std::get_if<RiskVocabulary>(&v)) {
        const auto m = parse_risk_margin(balance_body, *vocab);
        const auto* snap = std::get_if<MarginSnapshot>(&m);
        check(snap != nullptr && snap->details.size() == 3 && snap->details[0].first == "SPAN" &&
                  snap->details[0].second == std::optional<double>{30000.0} &&
                  snap->details[1].second == std::optional<double>{10000.25} && !snap->details[2].second,
              "details: values read, a missing path is empty (not an error)");
        if (snap != nullptr) {
            DashboardView view = sample_view();
            view.margin = *snap;
            const std::string page = render_dashboard_html(view, 2);
            check(contains(page, ">SPAN<") && contains(page, "Rs 30,000") && contains(page, ">Missing<"),
                  "details: shown as cards");
            check(contains(render_dashboard(view), "SPAN: Rs 30000.00"), "details: shown on the console");
        }
    }
    for (const std::string bad : {"SPAN", "SPAN:", "a-b:x.y", "S:x,S:y", "A:a,B:b,C:c,D:d,E:e,F:f,G:g"}) {
        MapConfigSource b;
        set_risk_vocabulary(b);
        b.set(std::string{key_risk_balance_detail_paths}, bad);
        check(std::holds_alternative<ConfigError>(load_risk_vocabulary(b)), "details: malformed refused");
    }

    const auto fields = list_json_fields(positions_body);
    const auto* lines = std::get_if<std::vector<std::string>>(&fields);
    check(lines != nullptr, "fields: listed");
    if (lines != nullptr) {
        std::string all;
        for (const std::string& l : *lines) {
            all += l + "\n";
        }
        check(contains(all, "result object\n") && contains(all, "result.rows array (4 items)\n") &&
                  contains(all, "result.rows.0.sa numeric-string\n") && contains(all, "result.rows.0.sym string\n") &&
                  contains(all, "type string\n"),
              "fields: paths and types of the first row");
        check(!contains(all, "80.50") && !contains(all, "NIFTY06OCT") && !contains(all, "7770101") &&
                  !contains(all, "success"),
              "fields: no value is listed");
        check(!contains(all, "result.rows.1"), "fields: arrays shown by their first element");
    }
    check(std::holds_alternative<RiskParseError>(list_json_fields("{")), "fields: malformed body");
}

MapConfigSource feed_environment()
{
    MapConfigSource s = full_environment();
    const MapConfigSource dhan = lt_test::synthetic_dhan_source();
    for (const std::string_view key :
         {key_dhan_auth_token_parameter, key_dhan_auth_client_parameter, key_dhan_code_ticker, key_dhan_code_quote,
          key_dhan_code_full, key_dhan_field_request_code, key_dhan_field_instrument_count,
          key_dhan_field_instrument_list, key_dhan_field_exchange_segment, key_dhan_field_security_id,
          key_dhan_security_id_format, key_dhan_batch_max, key_dhan_segments}) {
        s.set(std::string{key}, *dhan.get(key));
    }
    s.set(std::string{key_dhan_batch_max}, "100");
    s.set(std::string{key_risk_feed_segment}, "2");
    return s;
}

void test_driver_feed()
{
    // Without --feed-uri the feed is never touched.
    FakeEnvironment off;
    off.rest.respond(200, session_body());
    queue_good_refresh(off.rest);
    queue_good_refresh(off.rest);
    check(run_cli(off, full_args()) == risk_exit_stopped && off.feed_credential_reads == 0 &&
              off.feed_transports == 0 && off.feed.opened.empty() && contains(off.frames.back(), "Live prices: OFF"),
          "feed: off without --feed-uri");

    FakeEnvironment env;
    env.config = feed_environment();
    env.rest.respond(200, session_body());
    queue_good_refresh(env.rest);
    queue_good_refresh(env.rest);
    // Prices for the three open legs, one for another segment, one unknown id.
    env.feed.frames.push_back(DhanFeedFrame{DhanFeedFrameKind::PACKET, ticker_packet(2, 101, 90.0F)});
    env.feed.frames.push_back(DhanFeedFrame{DhanFeedFrameKind::PACKET, ticker_packet(2, 102, 70.0F)});
    env.feed.frames.push_back(DhanFeedFrame{DhanFeedFrameKind::PACKET, ticker_packet(2, 103, 15.0F)});
    env.feed.frames.push_back(DhanFeedFrame{DhanFeedFrameKind::PACKET, ticker_packet(1, 101, 999.0F)});
    env.feed.frames.push_back(DhanFeedFrame{DhanFeedFrameKind::PACKET, ticker_packet(2, 555, 1.0F)});
    const std::vector<std::string> args = with(with(full_args(), "--feed-uri=wss://stream.example.net/feed"),
                                               "--html-out=r.html");
    check(run_cli(env, args) == risk_exit_stopped, "feed: run stops normally");
    check(env.feed_credential_reads == 1 && env.feed_transports == 1, "feed: one credential read, one transport");
    check(env.feed.opened.size() == 1 && env.feed.opened[0].mode == DhanFeedMode::TICKER &&
              env.feed.opened[0].instruments ==
                  std::vector<DhanFeedInstrument>{{2, 101}, {2, 102}, {2, 103}},
          "feed: one Ticker subscription for the open legs' contracts");
    check(env.feed.closes == 1, "feed: closed on stop");
    if (!env.frames.empty()) {
        const std::string& f = env.frames.back();
        check(contains(f, "Live prices: CONNECTED 3/3"), "feed: connected, all priced");
        // 22450 CE: short 65 from 80.50, LTP 90.00 -> (90 - 80.5) x -65 = -617.50.
        check(contains(f, "    90.00 ") && contains(f, "-617.50") && !contains(f, "999.00"),
              "feed: LTP and market P&L; another segment ignored");
    }
    if (!env.snapshots.empty()) {
        const std::string& page = env.snapshots[0];
        check(contains(page, "<b>90.00</b> <span class=\"dim\">0s</span>") && contains(page, "-617.50") &&
                  contains(page, "CONNECTED</span> 3/3 priced") && contains(page, "Rs, at live (or broker) prices"),
              "feed: HTML shows the live price with its age and the market P&L");
    }
    for (const std::string_view secret : {std::string_view{"SYNFEEDC1"}, std::string_view{"SYNFEEDT2"},
                                          std::string_view{"stream.example.net"}}) {
        check(!contains(env.all_output(), secret), "feed: no feed credential or host in the output");
    }

    // A disconnect is counted and the price kept; positions that change
    // resubscribe.
    FakeEnvironment change;
    change.config = feed_environment();
    change.rest.respond(200, session_body());
    queue_good_refresh(change.rest);
    change.rest.respond(200, R"({"result":{"rows":[{"iid":"7770101","sym":"A","nq":"-65","sa":"80.5"}]}})");
    change.rest.respond(200, std::string{balance_body});
    std::vector<std::string> args2 = with(without(full_args(), "--max-refreshes"), "--max-refreshes=2");
    args2.push_back("--feed-uri=wss://stream.example.net/feed");
    check(run_cli(change, args2) == risk_exit_stopped && change.feed.opened.size() == 2 &&
              change.feed.opened[1].instruments == std::vector<DhanFeedInstrument>{{2, 101}},
          "feed: resubscribed when the open positions change");
    check(change.feed.closes == 2 && contains(change.frames.back(), "disconnects 0"),
          "feed: a planned close is not counted as a disconnect");

    // Feed configuration is checked before any credential is read.
    FakeEnvironment noseg;
    noseg.config = feed_environment();
    MapConfigSource without_segment = full_environment();
    noseg.config = without_segment;
    check(run_cli(noseg, with(full_args(), "--feed-uri=wss://stream.example.net/feed")) == risk_exit_setup_failed &&
              noseg.credential_reads == 0 && noseg.feed_credential_reads == 0,
          "feed: missing feed vocabulary refused before credentials");
    FakeEnvironment badseg;
    badseg.config = feed_environment();
    badseg.config.set(std::string{key_risk_feed_segment}, "9");
    check(run_cli(badseg, with(full_args(), "--feed-uri=wss://stream.example.net/feed")) == risk_exit_setup_failed &&
              contains(badseg.all_output(), "key=LT_RISK_FEED_SEGMENT"),
          "feed: a segment the vocabulary cannot encode is refused");
    check(refused_with(with(full_args(), "--feed-uri=https://stream.example.net/feed"), DrillArgError::INVALID_VALUE,
                       flag_feed_uri),
          "feed: wss only");
    check(refused_with(with(full_args(), "--LT_DHAN_FEED_URI=wss://stream.example.net/feed"),
                       DrillArgError::UNKNOWN_ARGUMENT),
          "feed: URI only through its flag");
}

std::vector<std::uint8_t> disconnect_packet(std::uint16_t reason)
{
    std::vector<std::uint8_t> b(10, 0);
    b[0] = 50;
    b[1] = 10;
    b[8] = static_cast<std::uint8_t>(reason & 0xFF);
    b[9] = static_cast<std::uint8_t>(reason >> 8);
    return b;
}

void test_feed_disconnect()
{
    check(read_feed_disconnect(disconnect_packet(807)) == std::optional<std::uint16_t>{std::uint16_t{807}},
          "disconnect: reason read");
    check(!read_feed_disconnect(ticker_packet(2, 101, 1.0F)) && !read_feed_disconnect(std::vector<std::uint8_t>(9, 50)),
          "disconnect: other packets and short ones are not disconnects");
    check(!read_feed_price(disconnect_packet(807)), "disconnect: carries no price");
    check(feed_disconnect_is_fatal(805) && feed_disconnect_is_fatal(810) && !feed_disconnect_is_fatal(800) &&
              !feed_disconnect_is_fatal(804),
          "disconnect: fatal reasons");
    check(feed_disconnect_meaning(806) == "market data not subscribed for this account" &&
              feed_disconnect_meaning(1) == "unknown reason",
          "disconnect: meanings");

    // A fatal reason closes the feed and stops every later reopen.
    FakeEnvironment env;
    env.config = feed_environment();
    env.rest.respond(200, session_body());
    for (int i = 0; i < 3; ++i) {
        queue_good_refresh(env.rest);
    }
    env.feed.frames.push_back(DhanFeedFrame{DhanFeedFrameKind::PACKET, disconnect_packet(807)});
    std::vector<std::string> args = with(without(full_args(), "--max-refreshes"), "--max-refreshes=3");
    args.push_back("--feed-uri=wss://stream.example.net/feed");
    args.push_back("--html-out=r.html");
    // Each refresh is 31 s apart, so a non-fatal drop would be reopened.
    args.push_back("--refresh-seconds=31");
    check(run_cli(env, args) == risk_exit_stopped && env.feed.opened.size() == 1, "disconnect: no reopen after 807");
    if (!env.frames.empty()) {
        check(contains(env.frames.back(), "venue reason 807 (access token expired) - STOPPED retrying"),
              "disconnect: reason shown on the console");
    }
    if (!env.snapshots.empty()) {
        check(contains(env.snapshots[0], "venue reason 807: access token expired") &&
                  contains(env.snapshots[0], "STOPPED retrying"),
              "disconnect: reason shown on the page");
    }

    // A non-fatal drop is reopened after 30 s.
    FakeEnvironment retry;
    retry.config = feed_environment();
    retry.feed.connect_on_open = false;
    retry.rest.respond(200, session_body());
    for (int i = 0; i < 3; ++i) {
        queue_good_refresh(retry.rest);
    }
    retry.feed.frames.push_back(DhanFeedFrame{DhanFeedFrameKind::PACKET, disconnect_packet(800)});
    std::vector<std::string> args2 = with(without(full_args(), "--max-refreshes"), "--max-refreshes=3");
    args2.push_back("--feed-uri=wss://stream.example.net/feed");
    args2.push_back("--refresh-seconds=31");
    check(run_cli(retry, args2) == risk_exit_stopped && retry.feed.opened.size() == 3,
          "disconnect: a non-fatal drop is retried every 30 s");
}

void test_driver_list_fields()
{
    FakeEnvironment env;
    env.rest.respond(200, session_body());
    queue_good_refresh(env.rest);
    check(run_cli(env, with(full_args(), "--list-fields")) == risk_exit_stopped && env.frames.empty() &&
              env.snapshots.empty(),
          "fields: lists and exits without a frame");
    check(env.rest.requests.size() == 3 && env.rest.requests[1].method == HttpMethod::GET &&
              env.rest.requests[2].method == HttpMethod::GET,
          "fields: one login, then two GETs");
    const std::string all = env.all_output();
    check(contains(all, "risk fields response=POSITIONS fields=") && contains(all, "risk fields response=BALANCE") &&
              contains(all, "  result.list.0.lim.span numeric-string") &&
              contains(all, "  result.rows.0.nq numeric-string"),
          "fields: both responses listed");
    check(!contains(all, "60000.50") && !contains(all, "80.50") && !contains(all, "NIFTY06OCT"),
          "fields: no value printed");
    check(refused_with(with(full_args(), "--list-fields=1"), DrillArgError::MALFORMED, flag_list_fields),
          "fields: no value on the flag");
}

void test_driver_html()
{
    check(refused_with(with(full_args(), "--html-out=risk.txt"), DrillArgError::INVALID_VALUE, flag_html_out),
          "html args: not an .html file");
    check(refused_with(with(full_args(), "--html-out="), DrillArgError::INVALID_VALUE, flag_html_out),
          "html args: empty path");
    check(refused_with(with(full_args(), "--html-out=.html"), DrillArgError::INVALID_VALUE, flag_html_out),
          "html args: no file name");
    const auto upper = parse_risk_arguments(view_of(with(full_args(), "--html-out=Risk.HTM")));
    check(std::holds_alternative<RiskOptions>(upper), "html args: .HTM accepted");

    // Without the flag nothing is written.
    FakeEnvironment plain;
    plain.rest.respond(200, session_body());
    queue_good_refresh(plain.rest);
    queue_good_refresh(plain.rest);
    check(run_cli(plain, full_args()) == risk_exit_stopped && plain.snapshots.empty(),
          "html: no flag, no file");

    // With it: one page per refresh, then a final stopped page.
    FakeEnvironment env;
    env.rest.respond(200, session_body());
    queue_good_refresh(env.rest);
    queue_good_refresh(env.rest);
    check(run_cli(env, with(full_args(), "--html-out=out\\risk.html")) == risk_exit_stopped,
          "html: run stops normally");
    check(env.snapshots.size() == 3 && env.snapshot_paths.size() == 3 &&
              env.snapshot_paths[0] == "out\\risk.html",
          "html: two refresh pages and one stopped page, at the given path");
    if (env.snapshots.size() == 3) {
        check(contains(env.snapshots[0], "refresh #1") && contains(env.snapshots[1], "refresh #2") &&
                  contains(env.snapshots[0], "http-equiv=\"refresh\""),
              "html: live pages reload");
        check(contains(env.snapshots[2], "Dashboard stopped") && !contains(env.snapshots[2], "http-equiv=\"refresh\""),
              "html: the last page says stopped and does not reload");
        check(contains(env.snapshots[1], "NIFTY06OCT22600CE") && contains(env.snapshots[1], "Net Delta"),
              "html: the page carries the live view");
    }
    const std::string all = env.all_output();
    for (const std::string_view secret : {cred_a, cred_b, session_value, gate_id, dealer,
                                          std::string_view{"api.example.com"}, std::string_view{"7770101"},
                                          std::string_view{"/s/pos"}}) {
        check(!contains(all, secret), "html: page holds no credential, token, id, host, or path");
    }

    // The operator's stop also leaves a stopped page.
    FakeEnvironment stop;
    stop.rest.respond(200, session_body());
    queue_good_refresh(stop.rest);
    stop.stop_after_waits = 1;
    check(run_cli(stop, with(without(full_args(), "--max-refreshes"), "--html-out=r.html")) == risk_exit_stopped &&
              stop.snapshots.size() == 2 && contains(stop.snapshots.back(), "Dashboard stopped"),
          "html: q or Ctrl+C leaves a stopped page");

    // A write failure is reported once and does not stop the dashboard.
    FakeEnvironment fails;
    fails.snapshot_fails = true;
    fails.rest.respond(200, session_body());
    queue_good_refresh(fails.rest);
    queue_good_refresh(fails.rest);
    check(run_cli(fails, with(full_args(), "--html-out=r.html")) == risk_exit_stopped &&
              fails.frames.size() == 2 &&
              std::count(fails.err_lines.begin(), fails.err_lines.end(), "risk html_error=WRITE_FAILED") == 1,
          "html: write failure reported once, console continues");

    // --pnl-html: a "Strategy P&L" tab linking to that page's file name.
    check(refused_with(with(full_args(), "--pnl-html=pnl.txt"), DrillArgError::INVALID_VALUE, flag_pnl_html),
          "pnl tab: not .html refused");
    check(refused_with(with(with(full_args(), "--pnl-html=a.html"), "--pnl-html=b.html"), DrillArgError::DUPLICATE,
                       flag_pnl_html),
          "pnl tab: duplicate refused");
    FakeEnvironment tab;
    tab.rest.respond(200, session_body());
    queue_good_refresh(tab.rest);
    queue_good_refresh(tab.rest);
    check(run_cli(tab, with(with(full_args(), "--html-out=r.html"), "--pnl-html=out\\strategy_pnl.html")) ==
              risk_exit_stopped,
          "pnl tab: run stops normally");
    check(!tab.snapshots.empty() && contains(tab.snapshots[0], "href=\"strategy_pnl.html\"") &&
              contains(tab.snapshots[0], ">Strategy P&amp;L</a>") && contains(tab.snapshots[0], ">Positions</span>") &&
              !contains(tab.snapshots[0], "out\\strategy"),
          "pnl tab: the page links to the P&L file by name, current page highlighted");
    check(!env.snapshots.empty() && !contains(env.snapshots[0], "Strategy P&amp;L"),
          "pnl tab: no tab without the flag");
}

}  // namespace

void test_recorder_snapshot()
{
    const std::string good =
        R"({"schema":"dhan_ltp_snapshot/1","written_utc_ns":1791193353232568500,"instruments":[)"
        R"({"security_id":101,"exchange_segment":2,"ltp":90.05,"receive_ts_utc_ns":1791193352000000000,"exchange_ts_epoch":0},)"
        R"({"security_id":13,"exchange_segment":0,"ltp":22524.80,"receive_ts_utc_ns":1791193351000000000,"exchange_ts_epoch":0},)"
        R"({"security_id":"x","exchange_segment":2,"ltp":1.0,"receive_ts_utc_ns":1}]})";
    const std::optional<RecorderSnapshot> snap = parse_recorder_snapshot(good);
    check(snap.has_value() && snap->written_utc_ns == 1791193353232568500LL, "recorder: exact written time");
    if (snap) {
        const auto it = snap->prices.find({std::uint8_t{2}, std::int64_t{101}});
        check(it != snap->prices.end() && near(it->second.ltp, 90.05, 1e-9) &&
                  it->second.receive_utc_ns == 1791193352000000000LL,
              "recorder: option price and receive time");
        check(snap->prices.size() == 2 && snap->prices.count({std::uint8_t{0}, std::int64_t{13}}) == 1,
              "recorder: keyed by segment and id; a malformed row skipped");
    }
    check(!parse_recorder_snapshot(R"({"schema":"other/1","written_utc_ns":1,"instruments":[]})"),
          "recorder: other schema refused");
    check(!parse_recorder_snapshot(R"({"schema":"dhan_ltp_snapshot/1","instruments":[]})"),
          "recorder: no written time refused");
    check(!parse_recorder_snapshot("{not json"), "recorder: malformed refused");
    const std::optional<RecorderSnapshot> empty =
        parse_recorder_snapshot(R"({"schema":"dhan_ltp_snapshot/1","written_utc_ns":5,"instruments":[]})");
    check(empty.has_value() && empty->prices.empty(), "recorder: empty list accepted");
}

void test_broker_pnl_and_margin_estimate()
{
    // Realized: the broker's figure when given and not 0, with the fills
    // figure kept as a check.
    RiskPosition closed = venue_row(65, 72.45, 65, 82.60);
    closed.realized = 650.0;
    const PositionPnl from_broker = position_pnl(closed, std::nullopt);
    check(from_broker.realized_from_broker && near(*from_broker.realized, 650.0, 1e-9) &&
              near(*from_broker.realized_fills, 659.75, 1e-9),
          "pnl: broker realized preferred, fills kept as a check");
    closed.realized = 0.0;
    const PositionPnl from_fills = position_pnl(closed, std::nullopt);
    check(!from_fills.realized_from_broker && near(*from_fills.realized, 659.75, 1e-9),
          "pnl: a broker 0 falls back to the fills");

    // Margin: flat book needs none.
    RiskParameters params;
    std::vector<PositionInput> flat{PositionInput{venue_row(65, 72.45, 65, 82.60), contract(22450, OptionType::PUT)}};
    const PortfolioRisk flat_risk = compute_portfolio_risk(flat, 22466.4, monday_1330_ist, params);
    check(flat_risk.margin.total == 0.0 && flat_risk.margin.short_qty == 0, "margin: flat book needs none");
    const PnlTotals totals = pnl_totals(flat, std::nullopt);
    check(totals.open_positions == 0 && totals.closed_positions == 1 && near(totals.realized, 659.75, 1e-9),
          "pnl totals: without analytics");

    // One short lot: SPAN = max(scan, 3% x spot x qty), exposure 2%.
    std::vector<PositionInput> one{PositionInput{position(-65), contract(22450, OptionType::PUT)}};
    one[0].position.sell_avg = 80.0;
    const PortfolioRisk r1 = compute_portfolio_risk(one, 22466.4, monday_1330_ist, params);
    const double notional = 22466.4 * 65.0;
    check(r1.margin.short_qty == 65 && near(r1.margin.exposure, 0.02 * notional, 1e-6) &&
              r1.margin.span >= 0.03 * notional - 1e-6 && r1.margin.span >= r1.margin.scan_risk &&
              near(r1.margin.total, r1.margin.span + r1.margin.exposure, 1e-6) && r1.margin.unmodelled == 0,
          "margin: one short lot");
    // A 6% fall costs a short ATM put about 6% of notional less its premium.
    check(r1.margin.scan_risk > 0.04 * notional && r1.margin.scan_risk < 0.07 * notional,
          "margin: scan risk in range for a short ATM put");

    // A short straddle needs less than two naked legs (the scan nets them).
    std::vector<PositionInput> straddle = one;
    straddle.push_back(PositionInput{position(-65), contract(22450, OptionType::CALL)});
    const PortfolioRisk r2 = compute_portfolio_risk(straddle, 22466.4, monday_1330_ist, params);
    check(r2.margin.short_qty == 130 && r2.margin.scan_risk < 2.0 * r1.margin.scan_risk,
          "margin: straddle offsets in the scan");

    // An unresolved open leg is counted as left out.
    std::vector<PositionInput> partial = one;
    partial.push_back(PositionInput{position(-65), std::nullopt});
    const PortfolioRisk r3 = compute_portfolio_risk(partial, 22466.4, monday_1330_ist, params);
    check(r3.margin.unmodelled == 1, "margin: unmodelled leg counted");

    const MarginUtilization u = margin_utilization(30000.0, 100000.0);
    check(u.pct && near(*u.pct, 30.0, 1e-9) && u.status == MarginStatus::NORMAL, "margin: used of capital");
    check(!margin_utilization(1.0, 0.0).pct, "margin: no capital is UNKNOWN");
}

void test_driver_balance_client()
{
    // The balance is fetched for the sub-account; the positions keep the
    // dealer code.
    FakeEnvironment env;
    env.rest.respond(200, session_body());
    queue_good_refresh(env.rest);
    queue_good_refresh(env.rest);
    check(run_cli(env, with(full_args(), "--balance-client-id=DLR01A70")) == risk_exit_stopped,
          "balance client: run stops normally");
    const auto& rq = env.rest.requests;
    check(rq.size() == 5 && rq[1].target == "https://api.example.com/v1/s/pos?view=NetSyn&cid=DLR01A" &&
              rq[2].target == "https://api.example.com/v1/s/bal?cid=DLR01A70",
          "balance client: positions keep the dealer code, balance uses the sub-account");
    check(!contains(env.all_output(), "DLR01A70"), "balance client: id not shown");
}

void test_driver_recorder_prices()
{
    FakeEnvironment env;
    env.rest.respond(200, session_body());
    queue_good_refresh(env.rest);
    queue_good_refresh(env.rest);
    // The fake clock is at 1791187200 s; written 1 s before.
    const std::int64_t written = 1791187200000000000LL - 1000000000LL;
    env.ltp_snapshot = SpotFile{
        R"({"schema":"dhan_ltp_snapshot/1","written_utc_ns":)" + std::to_string(written) +
            R"(,"instruments":[)"
            R"({"security_id":101,"exchange_segment":2,"ltp":90.0,"receive_ts_utc_ns":)" +
            std::to_string(written - 3000000000LL) +
            R"(},{"security_id":101,"exchange_segment":1,"ltp":999.0,"receive_ts_utc_ns":)" + std::to_string(written) +
            R"(}]})",
        std::chrono::seconds{1}};
    const std::vector<std::string> args =
        with(with(full_args(), "--ltp-file=state/ltp_snapshot.json"), "--html-out=r.html");
    check(run_cli(env, args) == risk_exit_stopped, "recorder prices: run stops normally");
    check(env.feed_credential_reads == 0 && env.feed_transports == 0, "recorder prices: no feed connection");
    if (!env.frames.empty()) {
        const std::string& f = env.frames.back();
        check(contains(f, "Live prices (Dhan recorder): LIVE 1/3 open positions priced"),
              "recorder prices: one of three open legs priced");
        // 22450 CE: short 65 from 80.50 at 90.00 -> -617.50.
        check(contains(f, "    90.00 ") && contains(f, "-617.50") && !contains(f, "999.00"),
              "recorder prices: LTP and market P&L; another segment ignored");
    }
    if (!env.snapshots.empty()) {
        check(contains(env.snapshots[0], "<b>90.00</b> <span class=\"dim\">4s</span>") &&
                  contains(env.snapshots[0], "LIVE</span> Dhan recorder"),
              "recorder prices: HTML shows the price age and the source");
    }

    // A stale snapshot is not used.
    FakeEnvironment old;
    old.rest.respond(200, session_body());
    queue_good_refresh(old.rest);
    queue_good_refresh(old.rest);
    old.ltp_snapshot = SpotFile{
        R"({"schema":"dhan_ltp_snapshot/1","written_utc_ns":1791187100000000000,"instruments":[)"
        R"({"security_id":101,"exchange_segment":2,"ltp":90.0,"receive_ts_utc_ns":1791187100000000000}]})",
        std::chrono::seconds{95}};
    check(run_cli(old, with(full_args(), "--ltp-file=x/ltp_snapshot.json")) == risk_exit_stopped &&
              !old.frames.empty() && contains(old.frames.back(), "STALE/NO FILE 0/3") &&
              !contains(old.frames.back(), "    90.00 "),
          "recorder prices: stale snapshot ignored");

    // With --ltp-file the feed is not opened even if --feed-uri is given.
    FakeEnvironment both;
    both.config = feed_environment();
    both.rest.respond(200, session_body());
    queue_good_refresh(both.rest);
    queue_good_refresh(both.rest);
    check(run_cli(both, with(with(full_args(), "--ltp-file=x/ltp_snapshot.json"),
                             "--feed-uri=wss://stream.example.net/feed")) == risk_exit_stopped &&
              both.feed_transports == 0 && both.feed.opened.empty(),
          "recorder prices: take precedence over the feed");
}

// Per-leg implied vol from the live price; calls / puts counts.
void test_market_iv()
{
    const double spot = 22466.4;
    const RiskParameters p{0.065, 0.135};
    const double t = 26.0 / 8760.0;
    // Round trip: the price at 16% gives back 16%.
    const OptionInputs at16{spot, 22450.0, t, 0.065, 0.16, OptionType::CALL};
    const auto g16 = black_scholes(at16);
    const auto iv = implied_vol(g16->price, at16);
    check(iv && near(*iv, 0.16, 1e-6), "implied vol: round trip 16%");
    const OptionInputs far{spot, 21000.0, t, 0.065, 0.30, OptionType::PUT};
    const auto gf = black_scholes(far);
    const auto ivf = implied_vol(gf->price, far);
    check(ivf && near(*ivf, 0.30, 1e-6), "implied vol: far OTM put 30%");
    check(!implied_vol(0.0, at16) && !implied_vol(-1.0, at16), "implied vol: no price refused");
    check(!implied_vol(10.0, OptionInputs{spot, 22450.0, 0.0, 0.065, 0.16, OptionType::CALL}), "implied vol: expired refused");
    check(!implied_vol(1.0, OptionInputs{spot, 22000.0, t, 0.065, 0.16, OptionType::CALL}), "implied vol: below intrinsic refused");

    // Book: short CE with a live price at 16% IV, long far PE hedge priced at 30%, short PE without a price.
    std::vector<PositionInput> in;
    in.push_back(PositionInput{position(-130), contract(22450, OptionType::CALL)});
    in.push_back(PositionInput{position(65), contract(21000, OptionType::PUT)});
    in.push_back(PositionInput{position(-65), contract(22450, OptionType::PUT)});
    in[0].ltp = g16->price;
    in[1].ltp = gf->price;
    const PortfolioRisk r = compute_portfolio_risk(in, spot, monday_1330_ist, p);
    check(r.positions[0].iv_from_market && near(*r.positions[0].iv, 0.16, 1e-6), "market IV: short CE at its own 16%");
    check(near(r.positions[0].delta, -130 * g16->delta, 1e-4) && near(r.positions[0].vega_per_pct, -130 * g16->vega_per_pct, 1e-3),
          "market IV: CE Greeks at 16%, not 13.5%");
    const auto gf135 = black_scholes(OptionInputs{spot, 21000.0, t, 0.065, 0.135, OptionType::PUT});
    check(r.positions[1].iv_from_market && near(r.positions[1].vega_per_pct, 65 * gf->vega_per_pct, 1e-9) &&
              r.positions[1].vega_per_pct > 1e6 * 65 * gf135->vega_per_pct,
          "market IV: far hedge has its real vega (about zero at 13.5%)");
    const auto g135 = black_scholes(OptionInputs{spot, 22450.0, t, 0.065, 0.135, OptionType::PUT});
    check(!r.positions[2].iv_from_market && near(*r.positions[2].iv, 0.135, 1e-12) &&
              near(r.positions[2].delta, -65 * g135->delta, 1e-9),
          "market IV: leg without a price uses the assumed IV");
    check(r.iv_market_legs == 2 && r.iv_assumed_legs == 1, "market IV: leg counts");
    check(r.call_legs == 1 && r.put_legs == 2 && r.call_lots_short == 2 && r.call_lots_long == 0 &&
              r.put_lots_short == 1 && r.put_lots_long == 1,
          "calls / puts: legs and lots short/long");
    check(near(r.stress[1][2], 0.0, 1e-6), "market IV: stress no shock, no P&L");
}

int main()
{
    test_black_scholes_reference();
    test_black_scholes_identities();
    test_black_scholes_edges();
    test_calendar();
    test_var();
    test_portfolio();
    test_market_iv();
    test_pnl();
    test_margin();
    test_vocabulary();
    test_positions_parser();
    test_margin_parser();
    test_spot();
    test_mapper_lookup();
    test_frame();
    test_fetch();
    test_compose_target();
    test_arguments();
    test_driver_guard();
    test_driver_run();
    test_driver_stale_and_stop();
    test_driver_failures();
    test_html();
    test_driver_html();
    test_feed_price();
    test_margin_details_and_fields();
    test_driver_feed();
    test_driver_list_fields();
    test_feed_disconnect();
    test_recorder_snapshot();
    test_broker_pnl_and_margin_estimate();
    test_driver_recorder_prices();
    test_driver_balance_client();
    return lt_test::finish("test_risk_dashboard");
}
