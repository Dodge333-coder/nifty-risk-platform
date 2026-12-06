// The XTS session gateway at its offline boundaries (design 2026-10-07):
// frames, local session handling, handle swap, target and handle refusals,
// the shared order-book cache, re-login with retry only for idempotent
// calls, pacing, the audit log, the client transport over an in-memory
// channel, and one round trip over a real local named pipe.
// No socket is opened. Hosts are RFC 2606 reserved names; every credential,
// name, and value is synthetic.

#include "test_support.hpp"

#include <live_transport/xts_gateway.hpp>

#include <atomic>
#include <deque>
#include <map>
#include <optional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

using namespace live_transport;
using namespace trading_platform::adapters;
using lt_test::check;
using std::chrono::milliseconds;

namespace {

constexpr std::string_view base = "https://api.example.com/synth";
constexpr std::string_view cred_a = "SYNAPP7";
constexpr std::string_view cred_b = "SYNSEC8";

bool contains(std::string_view text, std::string_view part)
{
    return text.find(part) != std::string_view::npos;
}

class FakeClock final : public DrillClock {
  public:
    std::chrono::steady_clock::time_point now() noexcept override { return now_; }
    void sleep_for(milliseconds d) noexcept override
    {
        now_ += d;
        slept += d;
    }
    void advance(milliseconds d) noexcept { now_ += d; }
    milliseconds slept{0};

  private:
    std::chrono::steady_clock::time_point now_{std::chrono::steady_clock::time_point{} +
                                              std::chrono::hours{1}};
};

// A broker that issues TOKREAL<n> per login and refuses (401) any other token.
class FakeBroker final : public HttpTransportPort {
  public:
    HttpResult send(const HttpRequest& request) noexcept override
    {
        try {
            requests.push_back(request);
            if (request.target == std::string{base} + "/s") {
                ++logins;
                token = "TOKREAL" + std::to_string(logins);
                return HttpResponse{200, {}, R"({"result":{"token":")" + token + "\"}}"};
            }
            std::string sent;
            for (const HttpHeader& h : request.headers) {
                if (h.name == "authorization") {
                    sent = h.value;
                }
            }
            if (sent != token) {
                return HttpResponse{401, {}, R"({"type":"error","description":"Invalid Token"})"};
            }
            if (fail_next_unknown) {
                fail_next_unknown = false;
                return TransportFailure::OUTCOME_UNKNOWN;
            }
            if (const auto it = bodies.find(request.target); it != bodies.end()) {
                return HttpResponse{200, {}, it->second};
            }
            return HttpResponse{200, {}, R"({"type":"success","result":[]})"};
        } catch (...) {
            return TransportFailure::NOT_SENT;
        }
    }

    // Another login elsewhere: the gateway's token stops working.
    void invalidate() { token = "TOKOTHER"; }

    std::vector<HttpRequest> requests;
    std::map<std::string, std::string> bodies;  // GET target -> body
    std::string token;
    int logins{0};
    bool fail_next_unknown{false};
};

GatewayConfig config()
{
    MapConfigSource source;
    source.set(std::string{key_drill_session_app_key_field}, "appKey");
    source.set(std::string{key_drill_session_secret_field}, "secretKey");
    source.set(std::string{key_drill_token_path}, "result.token");
    source.set(std::string{key_drill_auth_header}, "authorization");
    source.set(std::string{key_drill_orders_array_path}, "result");
    auto c = load_gateway_config(source, base, "/s", "/book");
    return std::get<GatewayConfig>(std::move(c));
}

DrillRestCredentials creds()
{
    return DrillRestCredentials{std::move(*Credential::create(std::string{cred_a})),
                                std::move(*Credential::create(std::string{cred_b}))};
}

struct Rig {
    FakeClock clock;
    FakeBroker broker;
    std::vector<std::string> log;
    XtsGateway gateway{config(), broker, creds(), clock,
                       [this](std::string_view l) { log.emplace_back(l); }, 4242};

    [[nodiscard]] std::string all_log() const
    {
        std::string s;
        for (const std::string& l : log) {
            s += l + "\n";
        }
        return s;
    }
};

HttpRequest session_post(std::string op = "condor_session")
{
    return HttpRequest{std::move(op), HttpMethod::POST, std::string{base} + "/s",
                       {HttpHeader{"Content-Type", "application/json"}},
                       R"({"fa":"CLIENTKEY","fs":"CLIENTSECRET"})"};  // Synthetic markers (never forwarded).
}

std::string handle_from(const HttpResult& r)
{
    const std::string& b = r.response().body;
    const std::size_t at = b.find("GWH");
    return b.substr(at, b.find('"', at) - at);
}

HttpRequest with_handle(std::string op, HttpMethod m, std::string path, const std::string& handle,
                        std::string body = {})
{
    return HttpRequest{std::move(op), m, std::string{base} + path,
                       {HttpHeader{"authorization", handle}}, std::move(body)};
}

// ---------------------------------------------------------------------------

void test_frames()
{
    const HttpRequest req{"trend_place", HttpMethod::DELETE_, "https://x.example.com/a?b=1",
                          {HttpHeader{"h1", "v1"}, HttpHeader{"h2", ""}},
                          std::string{"body\0with nul", 13}};
    const auto back = decode_gateway_request(encode_gateway_request(req));
    check(back && *back == req, "frames: request round trip (method, headers, binary body)");
    const HttpResult ok{HttpResponse{201, {HttpHeader{"k", "v"}}, "{}"}};
    const auto ok_back = decode_gateway_result(encode_gateway_result(ok));
    check(ok_back && ok_back->has_response() && ok_back->response() == ok.response(),
          "frames: response round trip");
    const auto f = decode_gateway_result(encode_gateway_result(HttpResult{TransportFailure::OUTCOME_UNKNOWN}));
    check(f && !f->has_response() && f->failure() == TransportFailure::OUTCOME_UNKNOWN,
          "frames: failure round trip");
    std::string bad = encode_gateway_request(req);
    bad.pop_back();
    check(!decode_gateway_request(bad) && !decode_gateway_request("") &&
              !decode_gateway_result("junk"),
          "frames: truncated or foreign payload refused");
}

void test_session_local()
{
    Rig rig;
    check(rig.gateway.login() && rig.broker.logins == 1, "session: gateway logs in once");
    const HttpResult r = rig.gateway.handle(session_post());
    const std::string h = handle_from(r);
    check(r.has_response() && r.response().status == 200 && h.size() == 19 &&
              rig.broker.logins == 1 && rig.broker.requests.size() == 1,
          "session: a client login is answered locally with a handle; no broker login");
    check(!contains(r.response().body, "TOKREAL"), "session: the client never sees the broker token");
    const HttpResult out = rig.gateway.handle(
        HttpRequest{"condor_logout", HttpMethod::DELETE_, std::string{base} + "/s", {}, {}});
    check(out.has_response() && out.response().status == 200 && rig.broker.requests.size() == 1,
          "session: a client logout is answered locally, never forwarded");
    const std::string h2 = handle_from(rig.gateway.handle(session_post("trend_session")));
    check(h2 != h, "session: each client login gets its own handle");
}

void test_forward_and_refusals()
{
    Rig rig;
    rig.gateway.login();
    const std::string h = handle_from(rig.gateway.handle(session_post()));
    const HttpResult placed =
        rig.gateway.handle(with_handle("condor_place", HttpMethod::POST, "/orders", h, "{}"));
    check(placed.has_response() && placed.response().status == 200,
          "forward: a request with a known handle reaches the broker");
    const HttpRequest& up = rig.broker.requests.back();
    bool real = false;
    bool leaked = false;
    for (const HttpHeader& hd : up.headers) {
        real = real || (hd.name == "authorization" && hd.value == "TOKREAL1");
        leaked = leaked || contains(hd.value, "GWH");
    }
    check(real && !leaked, "forward: the handle is swapped for the broker token");

    const std::size_t before = rig.broker.requests.size();
    const HttpResult unknown =
        rig.gateway.handle(with_handle("condor_place", HttpMethod::POST, "/orders", "GWHnotissued0000", "{}"));
    const HttpResult none = rig.gateway.handle(
        HttpRequest{"condor_book", HttpMethod::GET, std::string{base} + "/book", {}, {}});
    check(unknown.response().status == 401 && none.response().status == 401 &&
              rig.broker.requests.size() == before,
          "refusal: unknown or missing handle answered 401 locally");
    const HttpResult outside = rig.gateway.handle(HttpRequest{
        "condor_place", HttpMethod::POST, "https://evil.example.org/orders",
        {HttpHeader{"authorization", h}}, "{}"});
    check(outside.response().status == 403 && rig.broker.requests.size() == before,
          "refusal: a target outside the base is never forwarded");
}

void test_book_cache()
{
    Rig rig;
    rig.gateway.login();
    const std::string a = handle_from(rig.gateway.handle(session_post("condor_session")));
    const std::string b = handle_from(rig.gateway.handle(session_post("trend_session")));
    const std::size_t before = rig.broker.requests.size();
    rig.gateway.handle(with_handle("condor_book", HttpMethod::GET, "/book", a));
    rig.clock.advance(milliseconds{300});
    const HttpResult second = rig.gateway.handle(with_handle("trend_book", HttpMethod::GET, "/book", b));
    check(second.response().status == 200 && rig.broker.requests.size() == before + 1 &&
              rig.gateway.stats().book_cache_hits == 1,
          "cache: two clients' book reads within the cache age cost one broker call");
    rig.clock.advance(milliseconds{1000});
    rig.gateway.handle(with_handle("condor_book", HttpMethod::GET, "/book", a));
    check(rig.broker.requests.size() == before + 2, "cache: an older cache is refreshed");
}

void test_relogin()
{
    {
        Rig rig;
        rig.gateway.login();
        const std::string h = handle_from(rig.gateway.handle(session_post()));
        rig.clock.advance(milliseconds{11000});  // Past the re-login interval of the first login.
        rig.broker.invalidate();
        const HttpResult r = rig.gateway.handle(with_handle("condor_book", HttpMethod::GET, "/book", h));
        check(r.response().status == 200 && rig.broker.logins == 2 && rig.gateway.stats().retries == 1,
              "relogin: a GET met with an auth failure logs in again and is retried once");
        check(contains(rig.all_log(), "auth_fail=YES relogin=PASS retried=YES"),
              "relogin: audited");
    }
    {
        Rig rig;
        rig.gateway.login();
        const std::string h = handle_from(rig.gateway.handle(session_post()));
        rig.clock.advance(milliseconds{11000});  // Past the re-login interval of the first login.
        rig.broker.invalidate();
        const HttpResult r =
            rig.gateway.handle(with_handle("condor_place", HttpMethod::POST, "/orders", h, "{}"));
        int places = 0;
        for (const HttpRequest& q : rig.broker.requests) {
            places += q.target == std::string{base} + "/orders" ? 1 : 0;
        }
        check(r.response().status == 401 && places == 1 && rig.broker.logins == 2 &&
                  contains(rig.all_log(), "retried=NO"),
              "relogin: an order met with an auth failure is never resent (refused to the client)");
        const HttpResult next =
            rig.gateway.handle(with_handle("condor_place", HttpMethod::POST, "/orders", h, "{}"));
        check(next.response().status == 200, "relogin: the next order uses the new session");
    }
    {
        Rig rig;
        rig.gateway.login();
        const std::string h = handle_from(rig.gateway.handle(session_post()));
        rig.clock.advance(milliseconds{11000});  // Past the re-login interval of the first login.
        rig.broker.invalidate();
        rig.gateway.handle(with_handle("condor_book", HttpMethod::GET, "/book", h));
        rig.broker.invalidate();
        rig.clock.advance(milliseconds{2000});
        const HttpResult r = rig.gateway.handle(with_handle("condor_pos", HttpMethod::GET, "/pos", h));
        check(r.response().status == 401 && rig.broker.logins == 2,
              "relogin: at most one re-login per interval");
    }
}

void test_pacing_and_unknown()
{
    Rig rig;
    rig.gateway.login();
    const std::string h = handle_from(rig.gateway.handle(session_post()));
    rig.gateway.handle(with_handle("condor_place", HttpMethod::POST, "/orders", h, "{}"));
    rig.gateway.handle(with_handle("condor_place", HttpMethod::POST, "/orders", h, "{}"));
    rig.gateway.handle(with_handle("condor_place", HttpMethod::POST, "/orders", h, "{}"));
    check(rig.clock.slept >= milliseconds{250}, "pacing: orders spaced by the order interval");
    rig.broker.fail_next_unknown = true;
    const std::size_t before = rig.broker.requests.size();
    const HttpResult r = rig.gateway.handle(with_handle("condor_place", HttpMethod::POST, "/orders", h, "{}"));
    check(!r.has_response() && r.failure() == TransportFailure::OUTCOME_UNKNOWN &&
              rig.broker.requests.size() == before + 1,
          "unknown: an unknown outcome is passed through, never resent");
}

void test_audit_redaction()
{
    Rig rig;
    rig.gateway.login();
    const std::string h = handle_from(rig.gateway.handle(session_post()));
    rig.gateway.handle(with_handle("condor_place", HttpMethod::POST, "/orders", h, R"({"secretbody":1})"));
    const std::string all = rig.all_log();
    check(contains(all, "gateway client=condor call=ORDER http_status=200") &&
              contains(all, "gateway step=LOGIN http_status=200 result=PASS"),
          "audit: one line per call, client from the operation prefix");
    check(!contains(all, "TOKREAL") && !contains(all, "GWH") && !contains(all, cred_a) &&
              !contains(all, cred_b) && !contains(all, "secretbody") && !contains(all, "CLIENTSECRET"),
          "audit: no token, handle, credential, or body logged");
}

// In-memory channel straight into a gateway.
class LoopChannel final : public FrameChannel {
  public:
    LoopChannel(XtsGateway& g, int& opened, bool fail_write, bool fail_read)
        : g_{g}, fail_write_{fail_write}, fail_read_{fail_read}
    {
        ++opened;
    }
    bool write_frame(std::string_view payload) noexcept override
    {
        last_request = std::string{payload};
        if (fail_write_) {
            return false;
        }
        const auto req = decode_gateway_request(payload);
        reply_ = encode_gateway_result(req ? g_.handle(*req) : HttpResult{TransportFailure::NOT_SENT});
        return true;
    }
    std::optional<std::string> read_frame() noexcept override
    {
        if (fail_read_) {
            return std::nullopt;
        }
        return reply_;
    }
    inline static std::string last_request;

  private:
    XtsGateway& g_;
    bool fail_write_;
    bool fail_read_;
    std::string reply_;
};

void test_client_transport()
{
    Rig rig;
    rig.gateway.login();
    int opened = 0;
    GatewayClientTransport t{[&] { return std::make_unique<LoopChannel>(rig.gateway, opened, false, false); }};
    const HttpResult s = t.send(session_post());
    check(s.has_response() && s.response().status == 200 && opened == 1,
          "client: login through the transport gets a handle");
    check(!contains(LoopChannel::last_request, "CLIENTSECRET") &&
              !contains(LoopChannel::last_request, "CLIENTKEY"),
          "client: a session request's body (credentials) is never sent to the gateway");
    const std::string h = handle_from(s);
    const HttpResult p = t.send(with_handle("condor_place", HttpMethod::POST, "/orders", h, "{}"));
    check(p.has_response() && p.response().status == 200 && opened == 1,
          "client: later requests reuse the channel");

    GatewayClientTransport no_gateway{[] { return std::unique_ptr<FrameChannel>{}; }};
    check(no_gateway.send(session_post()).failure() == TransportFailure::NOT_SENT,
          "client: no gateway -> NOT_SENT");
    GatewayClientTransport write_fails{
        [&] { return std::make_unique<LoopChannel>(rig.gateway, opened, true, false); }};
    check(write_fails.send(session_post()).failure() == TransportFailure::NOT_SENT,
          "client: request not written -> NOT_SENT");
    GatewayClientTransport read_fails{
        [&] { return std::make_unique<LoopChannel>(rig.gateway, opened, false, true); }};
    check(read_fails.send(with_handle("condor_place", HttpMethod::POST, "/orders", h, "{}")).failure() ==
              TransportFailure::OUTCOME_UNKNOWN,
          "client: written but no reply -> OUTCOME_UNKNOWN");
}

void test_named_pipe()
{
    const std::wstring name = L"\\\\.\\pipe\\xts_gateway_test_" + std::to_wstring(GetCurrentProcessId());
    std::atomic<bool> stop{false};
    std::thread server{[&] {
        serve_gateway_pipe(
            name,
            [](std::string_view payload) {
                const auto req = decode_gateway_request(payload);
                return encode_gateway_result(
                    HttpResponse{200, {}, req ? "echo:" + req->operation : std::string{"bad"}});
            },
            [&] { return stop.load(); });
    }};
    GatewayClientTransport t{[&] { return open_gateway_pipe(name, milliseconds{3000}, milliseconds{3000}); }};
    const HttpResult r = t.send(HttpRequest{"pipe_check", HttpMethod::GET, "https://x.example.com/", {}, {}});
    const HttpResult r2 = t.send(HttpRequest{"pipe_again", HttpMethod::GET, "https://x.example.com/", {}, {}});
    check(r.has_response() && r.response().body == "echo:pipe_check" && r2.has_response() &&
              r2.response().body == "echo:pipe_again",
          "pipe: two round trips over one local named-pipe connection");
    check(!serve_gateway_pipe(name, [](std::string_view) { return std::string{}; }, [] { return true; }),
          "pipe: a second server on the same name is refused");
    stop = true;
    server.join();
    check(!open_gateway_pipe(L"\\\\.\\pipe\\xts_gateway_absent_test", milliseconds{0}, milliseconds{100}),
          "pipe: no server -> no channel");
}


// ---------------------------------------------------------------------------
// Account limit
// ---------------------------------------------------------------------------

const std::string day_pos = std::string{base} + "/pos?view=Day";
const std::string net_pos = std::string{base} + "/pos?view=Net";

std::string positions_body(std::string_view rows)
{
    return R"({"type":"success","result":{"positionList":[)" + std::string{rows} + "]}}";
}

// Short 325 of 777 sold at 142.60 today (net -325); broker MTM figures given.
constexpr std::string_view short_row =
    R"({"Ins":"777","BQ":"0","SQ":"325","BA":"0","SA":"142.60","Q":"-325","RM":"0","UM":"-1000.00"})";

constexpr std::uint64_t risk_now_ns = 1791300000000000000ULL;

// The strategies' order vocabulary plus the flatten keys (LT_GW_FLATTEN=ON).
void set_flatten_keys(MapConfigSource& source)
{
    const std::pair<const char*, const char*> keys[] = {
        {"LT_STRATEGY_PLACE_INSTRUMENT_FIELD", "ins"},
        {"LT_STRATEGY_PLACE_QUANTITY_FIELD", "q"},
        {"LT_STRATEGY_PLACE_LIMIT_PRICE_FIELD", "px"},
        {"LT_STRATEGY_PLACE_SIDE_FIELD", "sd"},
        {"LT_STRATEGY_PLACE_SIDE_BUY_VALUE", "BUY"},
        {"LT_STRATEGY_PLACE_SIDE_SELL_VALUE", "SELL"},
        {"LT_STRATEGY_PLACE_TAG_FIELD", "tg"},
        {"LT_STRATEGY_PLACE_STATIC_STRINGS", "seg:NSEFO,prd:NRML,typ:LIMIT"},
        {"LT_STRATEGY_PLACE_ORDER_ID_PATH", "result.oid"},
        {"LT_STRATEGY_CANCEL_METHOD", "DELETE"},
        {"LT_STRATEGY_CANCEL_ORDER_ID_PARAM", "oid"},
        {"LT_STRATEGY_BOOK_TAG_FIELD", "tg"},
        {"LT_STRATEGY_BOOK_ORDER_ID_FIELD", "oid"},
        {"LT_STRATEGY_BOOK_STATUS_FIELD", "st"},
        {"LT_STRATEGY_BOOK_FILLED_FIELD", "fq"},
        {"LT_STRATEGY_STATUS_OPEN", "New"},
        {"LT_STRATEGY_STATUS_CANCELLED", "Cancelled"},
        {"LT_STRATEGY_STATUS_REJECTED", "Rejected"},
        {"LT_STRATEGY_STATUS_FILLED", "Filled"},
        {"LT_STRATEGY_TAG_PREFIX", "SG"},
        {"LT_STRATEGY_POLL_INTERVAL_MS", "1000"},
        {"LT_STRATEGY_STATE_TIMEOUT_MS", "5000"},
        {"LT_STRATEGY_FEED_SEGMENT", "2"},
        {"LT_STRATEGY_FEED_TIMEOUT_MS", "2000"},
        {"LT_GW_FLATTEN", "ON"},
        {"LT_GW_FLATTEN_CANCEL_PATH", "/orders"},
        {"LT_GW_RISK_FIELD_PRODUCT", "PT"},
        {"LT_GW_RISK_FIELD_SEGMENT", "SG"},
        {"LT_GW_FLATTEN_PRODUCT", "NRML"},
        {"LT_GW_FLATTEN_SEGMENT", "NSEFO"},
        {"LT_GW_FLATTEN_BOOK_INSTRUMENT_FIELD", "Ins"},
        {"LT_GW_FLATTEN_GRACE_S", "20"},
        {"LT_GW_FLATTEN_REPRICE_S", "15"},
        {"LT_GW_FLATTEN_MAX_QTY", "1755"},
        {"LT_GW_FLATTEN_BUFFER_PCT", "10"},
        {"LT_GW_FLATTEN_BUFFER_MIN", "5"}};
    for (const auto& [k, v] : keys) {
        source.set(k, v);
    }
}

struct RiskRig {
    FakeClock clock;
    FakeBroker broker;
    std::vector<std::string> log;
    std::map<std::string, std::string> files;
    std::optional<XtsGateway> gateway;
    std::uint64_t ltp_written_ns{0};
    std::uint64_t now_ns{risk_now_ns};
    int fail_reads{0};  // 2026-10-15: the next n reads of ltp.json fail.

    explicit RiskRig(std::uint64_t ltp_written_age_s = 1, std::string_view profit_lock = {},
                     bool flatten = false, bool amounts = false, std::string_view bands = {})
    {
        MapConfigSource source;
        source.set(std::string{key_drill_session_app_key_field}, "appKey");
        source.set(std::string{key_drill_session_secret_field}, "secretKey");
        source.set(std::string{key_drill_token_path}, "result.token");
        source.set(std::string{key_drill_auth_header}, "authorization");
        source.set(std::string{key_drill_orders_array_path}, "result");
        const std::pair<const char*, const char*> keys[] = {
            {"LT_GW_RISK_DAY_POSITIONS_PATH", "/pos?view=Day"},
            {"LT_GW_RISK_NET_POSITIONS_PATH", "/pos?view=Net"},
            {"LT_GW_RISK_PLACE_PATH", "/orders"},
            {"LT_GW_RISK_POSITIONS_ARRAY_PATH", "result.positionList"},
            {"LT_GW_RISK_FIELD_INSTRUMENT", "Ins"},
            {"LT_GW_RISK_FIELD_BUY_QTY", "BQ"},
            {"LT_GW_RISK_FIELD_SELL_QTY", "SQ"},
            {"LT_GW_RISK_FIELD_BUY_AVG", "BA"},
            {"LT_GW_RISK_FIELD_SELL_AVG", "SA"},
            {"LT_GW_RISK_FIELD_NET_QTY", "Q"},
            {"LT_GW_RISK_FIELD_REALIZED", "RM"},
            {"LT_GW_RISK_FIELD_UNREALIZED", "UM"},
            {"LT_GW_RISK_PLACE_INSTRUMENT_FIELD", "ins"},
            {"LT_GW_RISK_PLACE_SIDE_FIELD", "sd"},
            {"LT_GW_RISK_PLACE_QUANTITY_FIELD", "q"},
            {"LT_GW_RISK_SIDE_BUY_VALUE", "BUY"},
            {"LT_GW_RISK_LOSS_CAP", "15000"},
            {"LT_GW_RISK_KILL_FILE", "kill.json"},
            {"LT_GW_RISK_LTP_FILE", "ltp.json"}};
        for (const auto& [k, v] : keys) {
            source.set(k, v);
        }
        if (!profit_lock.empty()) {
            source.set("LT_GW_RISK_PROFIT_LOCK", std::string{profit_lock});
        }
        if (flatten) {
            set_flatten_keys(source);
        }
        if (amounts) {
            source.set("LT_GW_RISK_FIELD_BUY_AMOUNT", "BAm");
            source.set("LT_GW_RISK_FIELD_SELL_AMOUNT", "SAm");
        }
        if (!bands.empty()) {
            // As run live from 2026-10-12: Rs 20,000 base cap, bands above it.
            source.set("LT_GW_RISK_LOSS_CAP", "20000");
            source.set("LT_GW_RISK_BALANCE_PATH", "/bal?c=X");
            source.set("LT_GW_RISK_MARGIN_USED_PATH", "result.BalanceList.0.limitObject.RMSSubLimits.marginUtilized");
            source.set("LT_GW_RISK_MARGIN_BANDS", std::string{bands});
        }
        GatewayConfig c = std::get<GatewayConfig>(load_gateway_config(source, base, "/s", "/book"));
        c.risk = std::get<GatewayRiskConfig>(load_gateway_risk_config(source, base));
        gateway.emplace(std::move(c), broker, creds(), clock,
                        [this](std::string_view l) { log.emplace_back(l); }, 99);
        gateway->set_risk_io(GatewayRiskIo{
            [this](std::string_view path) -> std::optional<std::string> {
                if (fail_reads > 0 && path == "ltp.json") {
                    --fail_reads;
                    return std::nullopt;  // As in the 2-s file replace gap.
                }
                const auto it = files.find(std::string{path});
                if (it == files.end()) {
                    return std::nullopt;
                }
                return it->second;
            },
            [this](std::string_view path, std::string_view content) {
                files[std::string{path}] = std::string{content};
                return true;
            },
            [] { return std::string{"2026-10-07"}; },
            [this] { return now_ns; }});
        ltp_written_ns = risk_now_ns - ltp_written_age_s * 1000000000ULL;
        gateway->login();
    }

    void set_ltp_now(std::string_view rupees)
    {
        ltp_written_ns = now_ns;
        set_ltp(rupees);
    }

    [[nodiscard]] int places() const
    {
        int n = 0;
        for (const HttpRequest& r : broker.requests) {
            n += r.method == HttpMethod::POST && r.target == std::string{base} + "/orders" ? 1 : 0;
        }
        return n;
    }

    void set_ltp(std::string_view rupees)
    {
        files["ltp.json"] = R"({"written_utc_ns":)" + std::to_string(ltp_written_ns) +
                            R"(,"instruments":[{"security_id":777,"ltp":)" + std::string{rupees} + "}]}";
    }

    [[nodiscard]] std::string all_log() const
    {
        std::string s;
        for (const std::string& l : log) {
            s += l + "\n";
        }
        return s;
    }
};

void test_day_mtm_pure()
{
    const GatewayPositionRow rows[] = {{1, -325, std::int64_t{-100000}, std::int64_t{5}},
                                       {2, 0, std::nullopt, std::int64_t{-2000}}};
    check(gateway_day_mtm(rows) == std::int64_t{-102000},
          "risk: day MTM sums LTP-based figures, broker figures where no LTP");
    const GatewayPositionRow unknown[] = {{3, -65, std::nullopt, std::nullopt}};
    check(!gateway_day_mtm(unknown), "risk: a row with neither figure leaves the MTM unknown");
}

void test_cap_and_trip()
{
    {
        RiskRig rig;
        rig.broker.bodies[day_pos] = positions_body(short_row);
        rig.set_ltp("160.00");
        const GatewayRiskStatus s = rig.gateway->check_risk();
        check(s.positions_read && s.mtm_paise == std::int64_t{325 * 14260 - 325 * 16000} &&
                  s.open_positions == 1 && s.priced_from_ltp == 1 && !s.tripped &&
                  rig.files.count("kill.json") == 0,
              "risk: MTM = sold value - bought value + net x LTP (-5,655): not tripped");
    }
    {
        RiskRig rig;
        rig.broker.bodies[day_pos] = positions_body(short_row);
        rig.set_ltp("190.00");  // (142.60 - 190.00) x 325 = -15,405
        const GatewayRiskStatus first = rig.gateway->check_risk();
        check(!first.tripped && rig.files.count("kill.json") == 0 && contains(rig.all_log(), "breach=1_of_2"),
              "risk: one check past the cap does not trip yet (2026-10-15: needs 2 in a row)");
        rig.now_ns += 5000000000ULL;
        rig.set_ltp_now("190.00");
        const GatewayRiskStatus s = rig.gateway->check_risk();
        check(s.tripped && rig.gateway->tripped() && rig.files.count("kill.json") == 1 &&
                  contains(rig.files["kill.json"], R"("date":"2026-10-07")") &&
                  contains(rig.files["kill.json"], R"("reason":"MTM_CAP")") &&
                  contains(rig.all_log(), "event=KILL_SWITCH reason=MTM_CAP mtm_paise=-1540500"),
              "risk: MTM <= -15,000 trips the switch and writes today's kill file");

        // After the trip: opening refused locally, closing forwarded, crossing zero refused.
        rig.broker.bodies[net_pos] = positions_body(short_row);
        const std::string h = handle_from(rig.gateway->handle(session_post()));
        const std::size_t before = rig.broker.requests.size();
        const HttpResult open = rig.gateway->handle(with_handle(
            "condor_place", HttpMethod::POST, "/orders", h, R"({"ins":888,"sd":"SELL","q":325})"));
        check(open.response().status == 403 && contains(open.response().body, "kill switch"),
              "risk: after the trip an opening order is refused (403, never sent)");
        const HttpResult close = rig.gateway->handle(with_handle(
            "condor_place", HttpMethod::POST, "/orders", h, R"({"ins":777,"sd":"BUY","q":325})"));
        int places = 0;
        for (std::size_t i = before; i < rig.broker.requests.size(); ++i) {
            places += rig.broker.requests[i].target == std::string{base} + "/orders" ? 1 : 0;
        }
        check(close.response().status == 200 && places == 1,
              "risk: a closing order (BUY back the short) is forwarded");
        const HttpResult cross = rig.gateway->handle(with_handle(
            "condor_place", HttpMethod::POST, "/orders", h, R"({"ins":777,"sd":"BUY","q":650})"));
        check(cross.response().status == 403, "risk: an order that would cross zero is refused");
        const HttpResult cancel = rig.gateway->handle(
            with_handle("condor_cancel", HttpMethod::DELETE_, "/orders?id=5", h));
        check(cancel.response().status == 200, "risk: cancels always pass");
    }
    {
        RiskRig rig{120};  // Snapshot two minutes old: not used.
        rig.broker.bodies[day_pos] = positions_body(short_row);
        rig.set_ltp("190.00");
        const GatewayRiskStatus s = rig.gateway->check_risk();
        check(s.mtm_paise == std::int64_t{-100000} && s.priced_from_ltp == 0 && !s.tripped,
              "risk: a stale snapshot falls back to the broker's MTM figures");
    }
    {
        RiskRig rig;
        rig.files["kill.json"] = R"({"date":"2026-10-07","reason":"MANUAL"})";
        rig.broker.bodies[day_pos] = positions_body("");
        const GatewayRiskStatus s = rig.gateway->check_risk();
        check(s.tripped && contains(rig.all_log(), "KILL_SWITCH_SEEN source=KILL_FILE"),
              "risk: a manual kill file for today trips the gateway too");
    }
    {
        RiskRig rig;
        rig.files["kill.json"] = R"({"date":"2026-10-06","reason":"MANUAL"})";
        rig.broker.bodies[day_pos] = positions_body("");
        check(!rig.gateway->check_risk().tripped, "risk: yesterday's kill file is ignored");
    }
}

// 2026-10-15 false flatten: at 10:44:31 one check had open=14 priced=0 and valued every leg at the broker's figure
// (-25,925 against a real +3,900); an automated flatten acted on it. The gateway must not act on such a check.
constexpr std::string_view far_off_row =
    R"({"Ins":"777","BQ":"0","SQ":"325","BA":"0","SA":"142.60","Q":"-325","RM":"0","UM":"-20000"})";

void test_false_flatten_20261015()
{
    {
        RiskRig rig;
        rig.broker.bodies[day_pos] = positions_body(short_row);
        rig.set_ltp("160.00");
        check(rig.gateway->check_risk().priced_from_ltp == 1, "false flatten: priced check first");
        rig.fail_reads = 1;  // One failed read of the price file: retried, still priced.
        rig.now_ns += 5000000000ULL;
        rig.set_ltp_now("160.00");
        const GatewayRiskStatus s = rig.gateway->check_risk();
        check(s.priced_from_ltp == 1 && s.limits_checked && s.mtm_paise == std::int64_t{325 * 14260 - 325 * 16000},
              "false flatten: a failed price-file read is retried (the 2-s replace gap no longer drops prices)");
    }
    {
        // Every read fails for one check (3 attempts) and the broker's figure is far past the cap: no trip.
        RiskRig rig;
        rig.broker.bodies[day_pos] = positions_body(far_off_row);
        rig.set_ltp("150.00");
        rig.gateway->check_risk();
        rig.fail_reads = 3;
        rig.now_ns += 5000000000ULL;
        rig.set_ltp_now("150.00");
        GatewayRiskStatus s = rig.gateway->check_risk();
        check(s.priced_from_ltp == 0 && s.mtm_paise == std::int64_t{-2000000} && !s.limits_checked && !s.tripped &&
                  rig.files.count("kill.json") == 0 &&
                  contains(rig.all_log(), "open=1 priced=0 tripped=NO unpriced_checks=1 limits=SKIPPED_UNPRICED"),
              "false flatten: one check with an unpriced leg (broker figure -20,000 vs cap 15,000) is skipped, no trip");
        rig.now_ns += 5000000000ULL;
        rig.set_ltp_now("150.00");
        s = rig.gateway->check_risk();
        check(s.priced_from_ltp == 1 && s.limits_checked && !s.tripped,
              "false flatten: the next priced check carries on normally");
    }
    {
        // A leg the price file never carries (e.g. next week's expiry): after 3 checks in a row the broker's figure is
        // used again, with an alert, so a real loss on it is still capped.
        RiskRig rig;
        rig.broker.bodies[day_pos] = positions_body(far_off_row);
        bool tripped_early = false;
        for (int i = 0; i < 3; ++i) {
            rig.fail_reads = 3;
            tripped_early = tripped_early || rig.gateway->check_risk().tripped;
            rig.now_ns += 5000000000ULL;
        }
        check(!tripped_early && contains(rig.all_log(), "ALERT=UNPRICED_LEGS open=1 priced=0"),
              "false flatten: 3 unpriced checks in a row raise ALERT=UNPRICED_LEGS (no trip yet: 1 breach)");
        rig.fail_reads = 3;
        const GatewayRiskStatus s = rig.gateway->check_risk();
        check(s.tripped && contains(rig.files["kill.json"], R"("reason":"MTM_CAP")"),
              "false flatten: a persistently unpriced leg still trips the cap on broker figures (4th check)");
    }
    {
        // One priced check past the cap, then back inside, then past again: never 2 in a row, no trip.
        RiskRig rig;
        rig.broker.bodies[day_pos] = positions_body(short_row);
        rig.set_ltp("190.00");  // -15,405
        rig.gateway->check_risk();
        rig.now_ns += 5000000000ULL;
        rig.set_ltp_now("160.00");  // -5,655
        rig.gateway->check_risk();
        rig.now_ns += 5000000000ULL;
        rig.set_ltp_now("190.00");
        const GatewayRiskStatus s = rig.gateway->check_risk();
        check(!s.tripped && rig.files.count("kill.json") == 0,
              "false flatten: past the cap, back inside, past again = never 2 in a row: no trip");
    }
}

void test_profit_lock()
{
    {
        RiskRig rig{1, "9500"};
        rig.broker.bodies[day_pos] = positions_body(short_row);
        rig.set_ltp("115.00");  // (142.60 - 115.00) x 325 = +8,970
        const GatewayRiskStatus s = rig.gateway->check_risk();
        check(s.mtm_paise == std::int64_t{897000} && !s.tripped && rig.files.count("kill.json") == 0 &&
                  contains(rig.all_log(), "cap_paise=-1500000 lock_paise=+950000"),
              "lock: +8,970 is below the +9,500 lock: not tripped, lock shown in the log");
    }
    {
        RiskRig rig{1, "9500"};
        rig.broker.bodies[day_pos] = positions_body(short_row);
        rig.set_ltp("113.00");  // (142.60 - 113.00) x 325 = +9,620
        check(!rig.gateway->check_risk().tripped, "lock: one check past the lock does not trip yet");
        rig.now_ns += 5000000000ULL;
        rig.set_ltp_now("113.00");
        const GatewayRiskStatus s = rig.gateway->check_risk();
        check(s.tripped && rig.files.count("kill.json") == 1 &&
                  contains(rig.files["kill.json"], R"("reason":"PROFIT_LOCK")") &&
                  contains(rig.files["kill.json"], R"("profit_lock_paise":950000)") &&
                  contains(rig.all_log(), "event=KILL_SWITCH reason=PROFIT_LOCK mtm_paise=962000"),
              "lock: MTM >= +9,500 trips the same kill switch (reason PROFIT_LOCK)");
        check(!contains(rig.all_log(), "ALERT=STILL_OPEN"), "lock: no still-open alert right at the trip");

        // After the trip the same rules apply: opening refused, closing forwarded.
        rig.broker.bodies[net_pos] = positions_body(short_row);
        const std::string h = handle_from(rig.gateway->handle(session_post()));
        const HttpResult open = rig.gateway->handle(with_handle(
            "condor_place", HttpMethod::POST, "/orders", h, R"({"ins":888,"sd":"SELL","q":325})"));
        const HttpResult close = rig.gateway->handle(with_handle(
            "condor_place", HttpMethod::POST, "/orders", h, R"({"ins":777,"sd":"BUY","q":325})"));
        check(open.response().status == 403 && close.response().status == 200,
              "lock: after a profit trip opening is refused and closing passes");

        rig.now_ns += 20000000000ULL;
        rig.gateway->check_risk();
        check(!contains(rig.all_log(), "ALERT=STILL_OPEN"), "lock: no alert 20 s after the trip");
        rig.now_ns += 11000000000ULL;
        rig.gateway->check_risk();
        check(contains(rig.all_log(), "ALERT=STILL_OPEN open=1 since_trip_s=31 action=SQUARE_OFF_BY_HAND"),
              "lock: a position still open 31 s after the trip raises the still-open alert");
    }
    {
        RiskRig rig{1, "9500"};
        rig.broker.bodies[day_pos] = positions_body(short_row);
        rig.set_ltp("113.00");
        rig.gateway->check_risk();
        rig.broker.bodies[day_pos] = positions_body("");  // Flat.
        rig.now_ns += 60000000000ULL;
        rig.gateway->check_risk();
        check(!contains(rig.all_log(), "ALERT=STILL_OPEN"), "lock: flat after the trip: no alert");
    }
    {
        RiskRig rig;  // No lock configured: a big profit never trips.
        rig.broker.bodies[day_pos] = positions_body(short_row);
        rig.set_ltp("50.00");
        const GatewayRiskStatus s = rig.gateway->check_risk();
        check(!s.tripped && !contains(rig.all_log(), "lock_paise"), "lock: off unless configured");
    }
    {
        for (const char* bad : {"500", "600000", "abc"}) {
            MapConfigSource source;
            const std::pair<const char*, const char*> keys[] = {
                {"LT_GW_RISK_DAY_POSITIONS_PATH", "/pos?view=Day"}, {"LT_GW_RISK_NET_POSITIONS_PATH", "/pos?view=Net"},
                {"LT_GW_RISK_PLACE_PATH", "/orders"}, {"LT_GW_RISK_POSITIONS_ARRAY_PATH", "result.positionList"},
                {"LT_GW_RISK_FIELD_INSTRUMENT", "Ins"}, {"LT_GW_RISK_FIELD_BUY_QTY", "BQ"},
                {"LT_GW_RISK_FIELD_SELL_QTY", "SQ"}, {"LT_GW_RISK_FIELD_BUY_AVG", "BA"},
                {"LT_GW_RISK_FIELD_SELL_AVG", "SA"}, {"LT_GW_RISK_FIELD_NET_QTY", "Q"},
                {"LT_GW_RISK_FIELD_REALIZED", "RM"}, {"LT_GW_RISK_FIELD_UNREALIZED", "UM"},
                {"LT_GW_RISK_PLACE_INSTRUMENT_FIELD", "ins"}, {"LT_GW_RISK_PLACE_SIDE_FIELD", "sd"},
                {"LT_GW_RISK_PLACE_QUANTITY_FIELD", "q"}, {"LT_GW_RISK_SIDE_BUY_VALUE", "BUY"},
                {"LT_GW_RISK_LOSS_CAP", "15000"}, {"LT_GW_RISK_KILL_FILE", "kill.json"},
                {"LT_GW_RISK_LTP_FILE", "ltp.json"}, {"LT_GW_RISK_PROFIT_LOCK", bad}};
            for (const auto& [k, v] : keys) {
                source.set(k, v);
            }
            const auto r = load_gateway_risk_config(source, base);
            const auto* e = std::get_if<ConfigError>(&r);
            check(e != nullptr && e->kind == ConfigErrorKind::OUT_OF_RANGE && e->key == "LT_GW_RISK_PROFIT_LOCK",
                  std::string{"lock: invalid LT_GW_RISK_PROFIT_LOCK="} + bad + " is refused");
        }
    }
}

// Closed day rows exactly as the broker sent them on 2026-10-09 (averages with up to 16
// decimals; traded values exact). Correct day figure: Rs 17,871.75.
constexpr std::string_view long_decimal_rows =
    R"({"Ins":"101","BQ":"585","SQ":"585","BA":"2.066666666666667","SA":"1.8833333333333333","Q":"0","RM":"0","UM":"0","BAm":"1209","SAm":"1101.75"},)"
    R"({"Ins":"102","BQ":"585","SQ":"585","BA":"2.033333333333333","SA":"1.8166666666666667","Q":"0","RM":"0","UM":"0","BAm":"1189.5","SAm":"1062.75"},)"
    R"({"Ins":"103","BQ":"195","SQ":"195","BA":"171.66666666666666","SA":"131.26666666666668","Q":"0","RM":"0","UM":"0","BAm":"33475","SAm":"25597"},)"
    R"({"Ins":"104","BQ":"455","SQ":"455","BA":"67.19285714285714","SA":"124.3","Q":"0","RM":"0","UM":"0","BAm":"30572.75","SAm":"56556.5"})";

void test_long_decimal_averages()
{
    {
        // Before the fix rows 101 and 102 (16 decimals) had no figure and counted the
        // broker's 0: Rs 18,107.05 instead of 17,871.75 (live 2026-10-09: Rs 232 high).
        RiskRig rig;
        rig.broker.bodies[day_pos] = positions_body(long_decimal_rows);
        const GatewayRiskStatus s = rig.gateway->check_risk();
        check(s.positions_read && s.mtm_paise == std::int64_t{1787305},
              "risk: averages with 16 decimals are read (rounded to the paisa), not dropped");
    }
    {
        RiskRig rig{1, {}, false, true};
        rig.broker.bodies[day_pos] = positions_body(long_decimal_rows);
        const GatewayRiskStatus s = rig.gateway->check_risk();
        check(s.positions_read && s.mtm_paise == std::int64_t{1787175},
              "risk: with the traded-value fields the day MTM is exact (Rs 17,871.75)");
    }
    {
        // Open short with traded values: sell value - buy value + net x LTP.
        RiskRig rig{1, {}, false, true};
        rig.broker.bodies[day_pos] = positions_body(
            R"({"Ins":"777","BQ":"0","SQ":"325","BA":"0","SA":"142.6","Q":"-325","RM":"0","UM":"0","BAm":"0","SAm":"46345"})");
        rig.set_ltp("160.00");
        const GatewayRiskStatus s = rig.gateway->check_risk();
        check(s.mtm_paise == std::int64_t{4634500 - 325 * 16000} && s.priced_from_ltp == 1,
              "risk: an open row with traded values is valued at LTP (-5,655)");
    }
    {
        // A non-numeric tail is still refused (no figure, not a guess).
        RiskRig rig;
        rig.broker.bodies[day_pos] = positions_body(
            R"({"Ins":"105","BQ":"65","SQ":"65","BA":"1.0012x","SA":"2","Q":"0","RM":"0","UM":"0"})");
        const GatewayRiskStatus s = rig.gateway->check_risk();
        check(s.mtm_paise == std::int64_t{0}, "risk: an unreadable average falls back to the broker's figure");
    }
    for (const char* only : {"LT_GW_RISK_FIELD_BUY_AMOUNT", "LT_GW_RISK_FIELD_SELL_AMOUNT"}) {
        MapConfigSource source;
        const std::pair<const char*, const char*> keys[] = {
            {"LT_GW_RISK_DAY_POSITIONS_PATH", "/pos?view=Day"}, {"LT_GW_RISK_NET_POSITIONS_PATH", "/pos?view=Net"},
            {"LT_GW_RISK_PLACE_PATH", "/orders"}, {"LT_GW_RISK_POSITIONS_ARRAY_PATH", "result.positionList"},
            {"LT_GW_RISK_FIELD_INSTRUMENT", "Ins"}, {"LT_GW_RISK_FIELD_BUY_QTY", "BQ"},
            {"LT_GW_RISK_FIELD_SELL_QTY", "SQ"}, {"LT_GW_RISK_FIELD_BUY_AVG", "BA"},
            {"LT_GW_RISK_FIELD_SELL_AVG", "SA"}, {"LT_GW_RISK_FIELD_NET_QTY", "Q"},
            {"LT_GW_RISK_FIELD_REALIZED", "RM"}, {"LT_GW_RISK_FIELD_UNREALIZED", "UM"},
            {"LT_GW_RISK_PLACE_INSTRUMENT_FIELD", "ins"}, {"LT_GW_RISK_PLACE_SIDE_FIELD", "sd"},
            {"LT_GW_RISK_PLACE_QUANTITY_FIELD", "q"}, {"LT_GW_RISK_SIDE_BUY_VALUE", "BUY"},
            {"LT_GW_RISK_LOSS_CAP", "15000"}, {"LT_GW_RISK_KILL_FILE", "kill.json"},
            {"LT_GW_RISK_LTP_FILE", "ltp.json"}, {only, "X"}};
        for (const auto& [k, v] : keys) {
            source.set(k, v);
        }
        const auto r = load_gateway_risk_config(source, base);
        check(std::holds_alternative<ConfigError>(r),
              std::string{"risk: "} + only + " without its pair is refused");
    }
}

// ---------------------------------------------------------------------------
// Margin bands (sample values): < Rs 10L -> Rs 20k, 10-20L -> 30k, >= 20L -> 40k
// ---------------------------------------------------------------------------

constexpr std::string_view sample_bands = "1000000:30000,2000000:40000";
const std::string balance = std::string{base} + "/bal?c=X";

std::string balance_body(std::string_view margin_used)
{
    return R"({"type":"success","result":{"BalanceList":[{"limitObject":{"RMSSubLimits":{"marginUtilized":")" +
           std::string{margin_used} + R"("}}}]}})";
}

// Short 10,000 of 777 sold at 100.00: MTM = (100 - LTP) x 10,000.
constexpr std::string_view big_short =
    R"({"Ins":"777","BQ":"0","SQ":"10000","BA":"0","SA":"100.00","Q":"-10000","RM":"0","UM":"0"})";

MapConfigSource band_source(std::string_view bands)
{
    MapConfigSource source;
    const std::pair<const char*, const char*> keys[] = {
        {"LT_GW_RISK_DAY_POSITIONS_PATH", "/pos?view=Day"}, {"LT_GW_RISK_NET_POSITIONS_PATH", "/pos?view=Net"},
        {"LT_GW_RISK_PLACE_PATH", "/orders"}, {"LT_GW_RISK_POSITIONS_ARRAY_PATH", "result.positionList"},
        {"LT_GW_RISK_FIELD_INSTRUMENT", "Ins"}, {"LT_GW_RISK_FIELD_BUY_QTY", "BQ"},
        {"LT_GW_RISK_FIELD_SELL_QTY", "SQ"}, {"LT_GW_RISK_FIELD_BUY_AVG", "BA"},
        {"LT_GW_RISK_FIELD_SELL_AVG", "SA"}, {"LT_GW_RISK_FIELD_NET_QTY", "Q"},
        {"LT_GW_RISK_FIELD_REALIZED", "RM"}, {"LT_GW_RISK_FIELD_UNREALIZED", "UM"},
        {"LT_GW_RISK_PLACE_INSTRUMENT_FIELD", "ins"}, {"LT_GW_RISK_PLACE_SIDE_FIELD", "sd"},
        {"LT_GW_RISK_PLACE_QUANTITY_FIELD", "q"}, {"LT_GW_RISK_SIDE_BUY_VALUE", "BUY"},
        {"LT_GW_RISK_LOSS_CAP", "20000"}, {"LT_GW_RISK_PROFIT_LOCK", "20000"},
        {"LT_GW_RISK_KILL_FILE", "kill.json"}, {"LT_GW_RISK_LTP_FILE", "ltp.json"},
        {"LT_GW_RISK_BALANCE_PATH", "/bal?c=X"}, {"LT_GW_RISK_MARGIN_USED_PATH", "result.used"}};
    for (const auto& [k, v] : keys) {
        source.set(k, v);
    }
    source.set("LT_GW_RISK_MARGIN_BANDS", std::string{bands});
    return source;
}

void test_margin_bands_pure()
{
    const auto loaded = load_gateway_risk_config(band_source(sample_bands), base);
    check(std::holds_alternative<GatewayRiskConfig>(loaded), "bands: the sample bands load");
    const GatewayRiskConfig& rc = std::get<GatewayRiskConfig>(loaded);
    const auto at = [&](std::optional<std::int64_t> lakh_paise) { return gateway_band_limits(rc, lakh_paise); };
    constexpr std::int64_t lakh = 10000000;  // Rs 1,00,000 in paise.
    check(at(std::nullopt) == GatewayLimits{2000000, 2000000} && at(0) == GatewayLimits{2000000, 2000000} &&
              at(10 * lakh - 1) == GatewayLimits{2000000, 2000000},
          "bands: margin below Rs 10L (or unread) -> Rs 20,000 both ways");
    check(at(10 * lakh) == GatewayLimits{3000000, 3000000} && at(20 * lakh - 1) == GatewayLimits{3000000, 3000000},
          "bands: Rs 10L up to 20L -> Rs 30,000 both ways");
    check(at(20 * lakh) == GatewayLimits{4000000, 4000000} && at(40 * lakh) == GatewayLimits{4000000, 4000000} &&
              at(80 * lakh) == GatewayLimits{4000000, 4000000},
          "bands: Rs 20L and above (40L too) -> Rs 40,000 both ways");
    GatewayRiskConfig no_lock = rc;
    no_lock.profit_lock_paise = 0;
    check(gateway_band_limits(no_lock, 35 * lakh) == GatewayLimits{4000000, 0},
          "bands: with the profit lock off only the cap follows the band");

    const std::int64_t buf = 200000;
    const GatewayLimits k20{2000000, 2000000}, k30{3000000, 3000000}, k40{4000000, 4000000};
    check(gateway_next_limits(k20, k40, std::int64_t{2500000}, buf) == k40 &&
              gateway_next_limits(k20, k30, std::nullopt, buf) == k30,
          "next: a higher band applies at once (MTM known or not)");
    check(gateway_next_limits(k40, k20, std::int64_t{500000}, buf) == k20,
          "next: a lower band applies at once while the MTM is inside it");
    check(gateway_next_limits(k40, k20, std::int64_t{2500000}, buf) == GatewayLimits{2000000, 2700000},
          "next: +25,000 when the band drops to 20k: lock holds at 27,000, cap 20,000");
    check(gateway_next_limits(GatewayLimits{2000000, 2700000}, k20, std::int64_t{2200000}, buf) ==
                  GatewayLimits{2000000, 2400000} &&
              gateway_next_limits(GatewayLimits{2000000, 2400000}, k20, std::int64_t{2300000}, buf) ==
                  GatewayLimits{2000000, 2400000},
          "next: a held lock tightens as profit falls, never loosens as it rises");
    check(gateway_next_limits(k40, k20, std::int64_t{-2500000}, buf) == GatewayLimits{2700000, 2000000},
          "next: -25,000 when the band drops to 20k: cap holds at 27,000, lock 20,000");
    check(gateway_next_limits(k40, k20, std::nullopt, buf) == k40, "next: a lower band waits while MTM is unknown");
}

void test_margin_bands_live()
{
    {
        // 15L in use, +25,000: limit 30k, not tripped. Margin falls to 8L: the lock holds
        // at 27,000 (no trip); profit reaches 27,000: PROFIT_LOCK.
        RiskRig rig{1, "20000", false, false, sample_bands};
        rig.broker.bodies[day_pos] = positions_body(big_short);
        rig.broker.bodies[balance] = balance_body("1500000.25");
        rig.set_ltp("97.50");
        GatewayRiskStatus s = rig.gateway->check_risk();
        check(s.mtm_paise == std::int64_t{2500000} && s.margin_used_paise == std::int64_t{150000025} &&
                  s.limits == GatewayLimits{3000000, 3000000} && !s.tripped,
              "live: Rs 15L margin -> Rs 30,000 limits; +25,000 does not trip");
        check(contains(rig.all_log(),
                       "event=LIMITS cap_paise=-3000000 lock_paise=+3000000 margin_paise=150000025 margin_age_s=0 held=NO") &&
                  contains(rig.all_log(), "cap_paise=-3000000 lock_paise=+3000000 margin_paise=150000025 margin_age_s=0 open=1"),
              "live: the limit change and the margin are logged");
        rig.broker.bodies[balance] = balance_body("800000");
        rig.now_ns += 60000000000ULL;  // Next margin read.
        rig.set_ltp_now("97.50");
        s = rig.gateway->check_risk();
        check(!s.tripped && s.limits == GatewayLimits{2000000, 2700000} && rig.files.count("kill.json") == 0 &&
                  contains(rig.all_log(), "lock_paise=+2700000 margin_paise=80000000 margin_age_s=0 held=YES"),
              "live: margin drops to 8L with +25,000: no trip, the lock holds at 27,000");
        rig.now_ns += 5000000000ULL;
        rig.set_ltp_now("97.30");  // +27,000
        s = rig.gateway->check_risk();
        check(!s.tripped, "live: first check at the held 27,000 lock does not trip yet");
        rig.now_ns += 5000000000ULL;
        rig.set_ltp_now("97.30");
        s = rig.gateway->check_risk();
        check(s.tripped && contains(rig.files["kill.json"], R"("reason":"PROFIT_LOCK")") &&
                  contains(rig.files["kill.json"], R"("profit_lock_paise":2700000)"),
              "live: profit rising to the held 27,000 trips PROFIT_LOCK (limits in the kill file)");
    }
    {
        // 25L in use, -25,000: cap 40k. Margin 5L: cap holds at 27k. Loss eases to -15,000:
        // cap tightens to 20k. Loss -21,000: MTM_CAP at 20k.
        RiskRig rig{1, "20000", false, false, sample_bands};
        rig.broker.bodies[day_pos] = positions_body(big_short);
        rig.broker.bodies[balance] = balance_body("2500000");
        rig.set_ltp("102.50");
        check(!rig.gateway->check_risk().tripped, "live: Rs 25L margin -> Rs 40,000 cap; -25,000 does not trip");
        rig.broker.bodies[balance] = balance_body("500000");
        rig.now_ns += 60000000000ULL;
        rig.set_ltp_now("102.50");
        GatewayRiskStatus s = rig.gateway->check_risk();
        check(!s.tripped && s.limits.cap_paise == 2700000, "live: margin drops to 5L with -25,000: cap holds at 27,000");
        rig.now_ns += 5000000000ULL;  // Between margin reads the cap still tightens with the MTM.
        rig.set_ltp_now("101.50");
        s = rig.gateway->check_risk();
        check(!s.tripped && s.limits.cap_paise == 2000000, "live: loss eases to -15,000: cap back to 20,000");
        rig.now_ns += 5000000000ULL;
        rig.set_ltp_now("102.10");
        s = rig.gateway->check_risk();
        check(!s.tripped, "live: first check at -21,000 does not trip yet");
        rig.now_ns += 5000000000ULL;
        rig.set_ltp_now("102.10");
        s = rig.gateway->check_risk();
        check(s.tripped && contains(rig.files["kill.json"], R"("reason":"MTM_CAP")") &&
                  contains(rig.files["kill.json"], R"("cap_paise":2000000)"),
              "live: -21,000 then trips MTM_CAP at the 20,000 cap");
    }
    {
        // Balance never readable: the configured Rs 20,000 applies.
        RiskRig rig{1, "20000", false, false, sample_bands};
        rig.broker.bodies[day_pos] = positions_body(big_short);
        rig.set_ltp("97.90");  // +21,000
        rig.gateway->check_risk();
        rig.now_ns += 5000000000ULL;
        rig.set_ltp_now("97.90");
        const GatewayRiskStatus s = rig.gateway->check_risk();
        check(s.tripped && !s.margin_used_paise && contains(rig.all_log(), "margin=UNREAD"),
              "live: margin unread from the start -> Rs 20,000 applies (+21,000 trips)");
    }
    {
        // A failed read keeps the last band.
        RiskRig rig{1, "20000", false, false, sample_bands};
        rig.broker.bodies[day_pos] = positions_body(big_short);
        rig.broker.bodies[balance] = balance_body("1600000");
        rig.set_ltp("97.90");
        rig.gateway->check_risk();
        rig.broker.bodies[balance] = R"({"type":"success","result":{"BalanceList":[]}})";
        rig.now_ns += 60000000000ULL;
        rig.set_ltp_now("97.90");
        const GatewayRiskStatus s = rig.gateway->check_risk();
        check(!s.tripped && s.limits.cap_paise == 3000000 && s.margin_used_paise == std::int64_t{160000000} &&
                  contains(rig.all_log(), "margin_paise=160000000 margin_age_s=60 margin_read=FAILED"),
              "live: a failed margin read keeps the last band (30,000) and is logged");
    }
    {
        // Every 30 s: a margin change inside 30 s is not read; at 30 s it is.
        RiskRig rig{1, "20000", false, false, sample_bands};
        rig.broker.bodies[day_pos] = positions_body(big_short);
        rig.broker.bodies[balance] = balance_body("500000");
        rig.set_ltp_now("99.00");
        const auto balance_reads = [&rig] {
            int n = 0;
            for (const HttpRequest& r : rig.broker.requests) {
                n += r.target == balance ? 1 : 0;
            }
            return n;
        };
        rig.gateway->check_risk();
        rig.broker.bodies[balance] = balance_body("1500000");
        for (int i = 0; i < 5; ++i) {  // 5 s checks up to 25 s.
            rig.now_ns += 5000000000ULL;
            rig.set_ltp_now("99.00");
            rig.gateway->check_risk();
        }
        const bool inside = balance_reads() == 1 && rig.gateway->check_risk().limits.cap_paise == 2000000;
        rig.now_ns += 5000000000ULL;  // 30 s.
        rig.set_ltp_now("99.00");
        const GatewayRiskStatus s = rig.gateway->check_risk();
        check(inside && balance_reads() == 2 && s.limits.cap_paise == 3000000,
              "live: the balance is read every 30 s (one read in 25 s; the 15L band at 30 s)");
    }
    {
        RiskRig rig;  // Bands off: no balance read, nothing new in the log.
        rig.broker.bodies[day_pos] = positions_body(short_row);
        rig.gateway->check_risk();
        bool asked = false;
        for (const HttpRequest& r : rig.broker.requests) {
            asked = asked || r.target.find("/bal") != std::string::npos;
        }
        check(!asked && !contains(rig.all_log(), "margin"), "live: bands off -> balance never read");
    }
    // Configuration: all three keys or none; bands ascending, not below the base limits.
    {
        MapConfigSource source = band_source(sample_bands);
        source.set("LT_GW_RISK_MARGIN_USED_PATH", "");
        const auto r = load_gateway_risk_config(source, base);
        const auto* e = std::get_if<ConfigError>(&r);
        check(e && e->kind == ConfigErrorKind::MISSING && e->key == "LT_GW_RISK_MARGIN_USED_PATH",
              "config: a band key without the others is refused");
    }
    for (const char* bad : {"1000000:15000", "2000000:40000,1000000:30000", "1000000:40000,2000000:30000",
                            "1000000", "abc:30000", "0:30000", "1000000:600000"}) {
        const auto r = load_gateway_risk_config(band_source(bad), base);
        const auto* e = std::get_if<ConfigError>(&r);
        check(e && e->key == "LT_GW_RISK_MARGIN_BANDS", std::string{"config: bands \""} + bad + "\" refused");
    }
    {
        // A full set of realistic values.
        MapConfigSource source = band_source(sample_bands);
        source.set("LT_GW_RISK_BALANCE_PATH", "/interactive/user/balance?clientID=CLIENT01");
        source.set("LT_GW_RISK_MARGIN_USED_PATH", "result.BalanceList.0.limitObject.RMSSubLimits.marginUtilized");
        source.set("LT_GW_RISK_BAND_DROP_BUFFER", "2000");
        source.set("LT_GW_RISK_MARGIN_READ_S", "30");
        const auto r = load_gateway_risk_config(source, base);
        const auto* rc = std::get_if<GatewayRiskConfig>(&r);
        check(rc && rc->band_drop_buffer_paise == 200000 && rc->margin_bands.size() == 2 &&
                  rc->margin_read_interval == std::chrono::seconds{30} &&
                  rc->balance_target == std::string{base} + "/interactive/user/balance?clientID=CLIENT01" &&
                  rc->margin_used_path.size() == 6 && rc->margin_used_path[2] == "0",
              "config: realistic values load (buffer Rs 2,000, two bands, balance target)");
    }
    for (const char* bad : {"100", "60000", "x"}) {
        MapConfigSource source = band_source(sample_bands);
        source.set("LT_GW_RISK_BAND_DROP_BUFFER", bad);
        const auto r = load_gateway_risk_config(source, base);
        const auto* e = std::get_if<ConfigError>(&r);
        check(e && e->key == "LT_GW_RISK_BAND_DROP_BUFFER", std::string{"config: buffer "} + bad + " refused");
    }
    for (const char* bad : {"4", "601", "1m"}) {
        MapConfigSource source = band_source(sample_bands);
        source.set("LT_GW_RISK_MARGIN_READ_S", bad);
        const auto r = load_gateway_risk_config(source, base);
        const auto* e = std::get_if<ConfigError>(&r);
        check(e && e->key == "LT_GW_RISK_MARGIN_READ_S", std::string{"config: margin read "} + bad + " s refused");
    }
}

// Net-wise rows with product and segment (instrument 777).
std::string net_row(std::string_view qty, std::string_view product = "NRML", std::string_view ins = "777")
{
    return R"({"Ins":")" + std::string{ins} + R"(","BQ":"0","SQ":"0","BA":"0","SA":"0","Q":")" +
           std::string{qty} + R"(","RM":"0","UM":"0","PT":")" + std::string{product} + R"(","SG":"NSEFO"})";
}

std::string book_body(std::string_view rows)
{
    return R"({"type":"success","result":[)" + std::string{rows} + "]}";
}

std::string book_row(std::string_view tag, std::string_view id, std::string_view status, std::string_view ins = "777")
{
    return R"({"Ins":")" + std::string{ins} + R"(","tg":")" + std::string{tag} + R"(","oid":")" +
           std::string{id} + R"(","st":")" + std::string{status} + R"(","fq":"0"})";
}

std::string tag_of(const std::string& body)
{
    const std::size_t at = body.find(R"("tg":")");
    if (at == std::string::npos) {
        return {};
    }
    const std::size_t from = at + 6;
    return body.substr(from, body.find('"', from) - from);
}

void test_flatten_limit_pure()
{
    GatewayFlattenConfig c;  // 10%, min Rs 5, tick 5 paise.
    check(gateway_flatten_limit_paise(12000, true, c) == 13200 &&
              gateway_flatten_limit_paise(12000, false, c) == 10800,
          "flatten: limit = LTP +/- 10% (Rs 120 -> buy 132.00, sell 108.00)");
    check(gateway_flatten_limit_paise(200, true, c) == 700 && gateway_flatten_limit_paise(200, false, c) == 5,
          "flatten: the Rs 5 minimum applies; a sell never goes below one tick");
    check(gateway_flatten_limit_paise(10003, true, c) == 11005 &&
              gateway_flatten_limit_paise(10003, false, c) == 9000,
          "flatten: buy rounds up, sell down, to the tick");
}

void test_flatten_cycle()
{
    RiskRig rig{1, {}, true};
    rig.broker.bodies[day_pos] = positions_body("");  // Day MTM 0: only the manual trip trips.
    rig.broker.bodies[net_pos] = positions_body(net_row("-325"));
    rig.broker.bodies[std::string{base} + "/book"] = book_body("");
    rig.set_ltp_now("120.00");
    rig.gateway->check_risk();
    check(rig.places() == 0, "flatten: nothing placed before a trip");

    rig.gateway->trip("MANUAL");
    rig.now_ns += 10000000000ULL;
    rig.set_ltp_now("120.00");
    rig.gateway->check_risk();
    check(rig.places() == 0 && !contains(rig.all_log(), "gateway flatten"),
          "flatten: nothing in the 20 s grace (the strategies close first)");

    rig.now_ns += 11000000000ULL;  // 21 s after the trip.
    rig.set_ltp_now("120.00");
    rig.gateway->check_risk();
    check(rig.places() == 0 && contains(rig.all_log(), "gateway flatten ins=777 net=-325 wait=STABLE"),
          "flatten: first look after the grace only records the position (must be stable)");

    rig.now_ns += 5000000000ULL;
    rig.set_ltp_now("120.00");
    rig.gateway->check_risk();
    std::string place_body;
    for (const HttpRequest& r : rig.broker.requests) {
        if (r.method == HttpMethod::POST && r.target == std::string{base} + "/orders") {
            place_body = r.body;
        }
    }
    const std::string tag = tag_of(place_body);
    check(rig.places() == 1 && contains(place_body, R"("ins":777)") && contains(place_body, R"("sd":"BUY")") &&
              contains(place_body, R"("q":325)") && contains(place_body, R"("px":132.00)") &&
              contains(place_body, R"("prd":"NRML")") && tag.starts_with("GWF") &&
              contains(rig.all_log(), "event=PLACE side=BUY qty=325 limit_paise=13200 result=HTTP_200"),
          "flatten: a stable short is bought back: 325 at LTP + 10%, NRML, tagged GWF");

    // While the gateway's order works, a client order on the same instrument is refused.
    const std::string h = handle_from(rig.gateway->handle(session_post()));
    const HttpResult client = rig.gateway->handle(with_handle(
        "condor_place", HttpMethod::POST, "/orders", h, R"({"ins":777,"sd":"BUY","q":325})"));
    check(client.response().status == 403 && rig.places() == 1 &&
              contains(rig.all_log(), "why=GATEWAY_ORDER_WORKING ins=777"),
          "flatten: a client close on the same instrument is refused while GWF works");

    rig.broker.bodies[std::string{base} + "/book"] = book_body(book_row(tag, "9001", "New"));
    rig.now_ns += 5000000000ULL;
    rig.set_ltp_now("125.00");
    rig.gateway->check_risk();
    check(rig.places() == 1 && contains(rig.all_log(), "net=-325 wait=OWN_ORDER") &&
              !contains(rig.all_log(), "CANCEL_FOR_REPRICE"),
          "flatten: own order working (5 s): wait, no second order");

    rig.now_ns += 11000000000ULL;  // 16 s after the place.
    rig.set_ltp_now("125.00");
    const std::size_t before = rig.broker.requests.size();
    rig.gateway->check_risk();
    bool cancelled = false;
    for (std::size_t i = before; i < rig.broker.requests.size(); ++i) {
        cancelled = cancelled || (rig.broker.requests[i].method == HttpMethod::DELETE_ &&
                                  contains(rig.broker.requests[i].target, "/orders?oid=9001"));
    }
    check(cancelled && rig.places() == 1 && contains(rig.all_log(), "event=CANCEL_FOR_REPRICE result=HTTP_200"),
          "flatten: own order unfilled after 15 s is cancelled for a re-price");

    rig.broker.bodies[std::string{base} + "/book"] = book_body(book_row(tag, "9001", "Cancelled"));
    rig.now_ns += 5000000000ULL;
    rig.set_ltp_now("125.00");
    rig.gateway->check_risk();
    check(rig.places() == 2 && contains(rig.all_log(), "qty=325 limit_paise=13750 result=HTTP_200"),
          "flatten: after the cancel it is placed again at a fresh price (125 -> 137.50)");

    rig.broker.bodies[day_pos] = positions_body("");
    rig.broker.bodies[net_pos] = positions_body("");
    rig.broker.bodies[std::string{base} + "/book"] = book_body(book_row(tag, "9002", "Filled"));
    rig.now_ns += 5000000000ULL;
    rig.gateway->check_risk();
    rig.now_ns += 5000000000ULL;
    rig.gateway->check_risk();
    std::size_t flat_lines = 0;
    for (const std::string& l : rig.log) {
        flat_lines += l == "gateway flatten state=FLAT" ? 1 : 0;
    }
    check(rig.places() == 2 && flat_lines == 1, "flatten: flat -> state=FLAT logged once, nothing more placed");
}

void test_flatten_refusals()
{
    const auto run = [](std::string net_rows, std::string book, std::string_view ltp) {
        auto rig = std::make_unique<RiskRig>(1, std::string_view{}, true);
        rig->broker.bodies[day_pos] = positions_body("");
        rig->broker.bodies[net_pos] = positions_body(net_rows);
        rig->broker.bodies[std::string{base} + "/book"] = book_body(book);
        rig->gateway->trip("MANUAL");
        for (int i = 0; i < 3; ++i) {
            rig->now_ns += 21000000000ULL;
            if (!ltp.empty()) {
                rig->set_ltp_now(ltp);
            }
            rig->gateway->check_risk();
        }
        return rig;
    };
    {
        const auto rig = run(net_row("-325", "MIS"), "", "120.00");
        check(rig->places() == 0 && contains(rig->all_log(), "ALERT=CANNOT_FLATTEN why=PRODUCT_OR_SEGMENT"),
              "flatten: another product (MIS) is never closed by the gateway: alert");
    }
    {
        const auto rig = run(net_row("-325", "NRML", "778"), "", "120.00");
        check(rig->places() == 0 && contains(rig->all_log(), "ins=778 net=-325 ALERT=CANNOT_FLATTEN why=NO_PRICE"),
              "flatten: no fresh LTP for the instrument: alert, nothing placed");
    }
    {
        const auto rig = run(net_row("-325"), book_row("SG000000000123", "77", "New"), "120.00");
        check(rig->places() == 0 && contains(rig->all_log(), "wait=WORKING_ORDER"),
              "flatten: a strategy's order still working on it: wait");
    }
    {
        const auto rig = run(net_row("130"), "", "120.00");
        const auto& reqs = rig->broker.requests;
        bool sell = false;
        for (const HttpRequest& r : reqs) {
            sell = sell || (r.method == HttpMethod::POST && contains(r.body, R"("sd":"SELL")") &&
                            contains(r.body, R"("q":130)") && contains(r.body, R"("px":108.00)"));
        }
        check(rig->places() == 1 && sell, "flatten: a long is sold: 130 at LTP - 10%");
        check(contains(rig->all_log(), "net=130 wait=SETTLING"),
              "flatten: same net, own order not confirmed cancelled: no second order (fill may lag)");
    }
    {
        const auto rig = run(net_row("-2000"), "", "120.00");
        check(rig->places() == 1 && contains(rig->all_log(), "side=BUY qty=1755 "),
              "flatten: one order at most LT_GW_FLATTEN_MAX_QTY (freeze limit)");
    }
    {
        auto rig = std::make_unique<RiskRig>(1, std::string_view{}, false);  // Flatten off.
        rig->broker.bodies[day_pos] = positions_body(net_row("-325"));
        rig->broker.bodies[net_pos] = positions_body(net_row("-325"));
        rig->gateway->trip("MANUAL");
        for (int i = 0; i < 3; ++i) {
            rig->now_ns += 21000000000ULL;
            rig->set_ltp_now("120.00");
            rig->gateway->check_risk();
        }
        check(rig->places() == 0 && !contains(rig->all_log(), "gateway flatten"),
              "flatten: off unless LT_GW_FLATTEN=ON (never places an order)");
    }
    {
        const char* bad[][2] = {{"LT_GW_FLATTEN_PRODUCT", "MIS"},
                                {"LT_GW_FLATTEN_SEGMENT", "NSECM"},
                                {"LT_GW_FLATTEN_GRACE_S", "2"},
                                {"LT_GW_FLATTEN_MAX_QTY", "0"},
                                {"LT_GW_FLATTEN_CANCEL_PATH", "orders"},
                                {"LT_GW_FLATTEN", "YES"}};
        for (const auto& [key, value] : bad) {
            MapConfigSource source;
            const std::pair<const char*, const char*> keys[] = {
                {"LT_GW_RISK_DAY_POSITIONS_PATH", "/pos?view=Day"}, {"LT_GW_RISK_NET_POSITIONS_PATH", "/pos?view=Net"},
                {"LT_GW_RISK_PLACE_PATH", "/orders"}, {"LT_GW_RISK_POSITIONS_ARRAY_PATH", "result.positionList"},
                {"LT_GW_RISK_FIELD_INSTRUMENT", "Ins"}, {"LT_GW_RISK_FIELD_BUY_QTY", "BQ"},
                {"LT_GW_RISK_FIELD_SELL_QTY", "SQ"}, {"LT_GW_RISK_FIELD_BUY_AVG", "BA"},
                {"LT_GW_RISK_FIELD_SELL_AVG", "SA"}, {"LT_GW_RISK_FIELD_NET_QTY", "Q"},
                {"LT_GW_RISK_FIELD_REALIZED", "RM"}, {"LT_GW_RISK_FIELD_UNREALIZED", "UM"},
                {"LT_GW_RISK_PLACE_INSTRUMENT_FIELD", "ins"}, {"LT_GW_RISK_PLACE_SIDE_FIELD", "sd"},
                {"LT_GW_RISK_PLACE_QUANTITY_FIELD", "q"}, {"LT_GW_RISK_SIDE_BUY_VALUE", "BUY"},
                {"LT_GW_RISK_LOSS_CAP", "15000"}, {"LT_GW_RISK_KILL_FILE", "kill.json"},
                {"LT_GW_RISK_LTP_FILE", "ltp.json"}};
            for (const auto& [k, v] : keys) {
                source.set(k, v);
            }
            set_flatten_keys(source);
            source.set(key, value);
            const auto r = load_gateway_risk_config(source, base);
            const auto* e = std::get_if<ConfigError>(&r);
            check(e != nullptr && e->key == key,
                  std::string{"flatten: invalid "} + key + "=" + value + " is refused");
        }
    }
}

void test_handles_survive_restart()
{
    std::map<std::string, std::string> files;
    const auto io = [&files](std::string today) {
        return GatewayRiskIo{
            [&files](std::string_view path) -> std::optional<std::string> {
                const auto it = files.find(std::string{path});
                if (it == files.end()) {
                    return std::nullopt;
                }
                return it->second;
            },
            [&files](std::string_view path, std::string_view content) {
                files[std::string{path}] = std::string{content};
                return true;
            },
            [today] { return today; }, [] { return std::uint64_t{1}; }};
    };
    FakeClock clock;
    FakeBroker broker;
    std::vector<std::string> log;
    GatewayConfig c1 = config();
    c1.handles_file = "handles.txt";
    std::string h;
    {
        XtsGateway first{c1, broker, creds(), clock, [&](std::string_view l) { log.emplace_back(l); }, 1};
        first.set_risk_io(io("2026-10-07"));
        first.login();
        h = handle_from(first.handle(session_post()));
    }
    clock.advance(milliseconds{20000});
    XtsGateway second{c1, broker, creds(), clock, [&](std::string_view l) { log.emplace_back(l); }, 2};
    second.set_risk_io(io("2026-10-07"));
    second.login();
    const HttpResult r = second.handle(with_handle("condor_book", HttpMethod::GET, "/book", h));
    check(r.response().status == 200 && !contains(files["handles.txt"], "TOKREAL"),
          "handles: a restarted gateway accepts handles issued earlier today (file holds no token)");
    XtsGateway next_day{c1, broker, creds(), clock, [&](std::string_view l) { log.emplace_back(l); }, 3};
    next_day.set_risk_io(io("2026-10-08"));
    next_day.login();
    check(next_day.handle(with_handle("condor_book", HttpMethod::GET, "/book", h)).response().status == 401,
          "handles: yesterday's handles are refused");
}


void test_direct_marker()
{
    const bool before = direct_xts_session_marked();
    mark_direct_xts_session();
    check(!before && direct_xts_session_marked(),
          "marker: a direct-mode process is visible to the gateway's start check");
}

}  // namespace

int main()
{
    test_frames();
    test_session_local();
    test_forward_and_refusals();
    test_book_cache();
    test_relogin();
    test_pacing_and_unknown();
    test_audit_redaction();
    test_client_transport();
    test_named_pipe();
    test_day_mtm_pure();
    test_cap_and_trip();
    test_long_decimal_averages();
    test_false_flatten_20261015();
    test_profit_lock();
    test_margin_bands_pure();
    test_margin_bands_live();
    test_flatten_limit_pure();
    test_flatten_cycle();
    test_flatten_refusals();
    test_handles_survive_restart();
    test_direct_marker();
    return lt_test::finish("test_xts_gateway");
}
