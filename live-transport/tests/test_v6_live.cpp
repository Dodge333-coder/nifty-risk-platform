// V6 resident process at its offline boundaries: feed packet decoding, the
// command line, a dry run, a shadow day (signals, no order), and a live day
// through fakes: index ramp -> CALL signal -> BUY at the ask -> stop -> SELL
// -> loser counted -> flat at the exit time. Also the signal engine itself.
// No socket is opened; every value is synthetic.

#include "test_support.hpp"

#include <live_transport/v6_live.hpp>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <limits>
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

// Spot 25012.40 -> center 25000. Strikes 24400..25600, both types: Dhan id 1000 + n, XTS 9000 + n.
std::string make_master(std::uint64_t base)
{
    std::string m = "ID,SYM,KIND,EXP,STRIKE,OT,LOT,TICK\n";
    std::uint64_t n = 0;
    for (int k = 24400; k <= 25600; k += 50) {
        for (const char* t : {"C", "P"}) {
            m += std::to_string(base + n++) + ",UNDX,OPTX,2026-10-08," + std::to_string(k) + "," + t + ",65,0.05\n";
        }
    }
    return m;
}
const std::string dhan_master = make_master(1000);
const std::string xts_master = make_master(9000);
const std::string health_json = R"({"status":"running","current_nifty_ltp": 25012.4})";

std::uint64_t dhan_id(int strike, bool call) { return 1000 + static_cast<std::uint64_t>((strike - 24400) / 50 * 2 + (call ? 0 : 1)); }
std::uint64_t xts_id(int strike, bool call) { return dhan_id(strike, call) + 8000; }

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

    std::map<std::uint64_t, std::uint64_t> price;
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

    std::optional<std::string> run_date() noexcept override { return date; }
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
    std::map<std::uint64_t, std::uint64_t> ltps;
    std::optional<std::uint64_t> frozen_at_ns;
    std::uint32_t start_minute{10 * 60};
    std::string date{"2026-10-07"};
    std::vector<std::string> out_lines;
    std::vector<std::string> err_lines;
    int credential_reads{0};
    std::size_t exit_after_orders{0};
    std::function<void(FakeEnvironment&)> hook;
};


// ---------------------------------------------------------------------------
// Packets
// ---------------------------------------------------------------------------

void put_u32(std::vector<std::uint8_t>& b, std::size_t at, std::uint32_t v)
{
    for (int i = 0; i < 4; ++i) b[at + static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(v >> (8 * i));
}
void put_f32(std::vector<std::uint8_t>& b, std::size_t at, double v)
{
    const float f = static_cast<float>(v);
    std::uint32_t bits = 0;
    std::memcpy(&bits, &f, sizeof f);
    put_u32(b, at, bits);
}
std::vector<std::uint8_t> header(std::uint8_t code, std::size_t len, std::uint8_t seg, std::uint32_t sid)
{
    std::vector<std::uint8_t> b(len, 0);
    b[0] = code;
    b[1] = static_cast<std::uint8_t>(len & 0xff);
    b[2] = static_cast<std::uint8_t>(len >> 8);
    b[3] = seg;
    put_u32(b, 4, sid);
    return b;
}
std::vector<std::uint8_t> ticker(std::uint32_t sid, double ltp)
{
    auto b = header(2, 16, 0, sid);
    put_f32(b, 8, ltp);
    return b;
}
std::vector<std::uint8_t> full(std::uint32_t sid, double ltp, double bid, double ask, std::uint32_t oi)
{
    auto b = header(8, 162, 2, sid);
    put_f32(b, 8, ltp);
    put_u32(b, 34, oi);
    put_f32(b, 62 + 12, bid);
    put_f32(b, 62 + 16, ask);
    return b;
}

void test_packets()
{
    {
        const auto b = full(1234, 200.5, 200.4, 200.6, 98765);
        std::size_t off = 0;
        V6Packet p;
        check(next_v6_packet(b, off, p) && p.kind == V6PacketKind::PRICE && p.segment == 2 && p.security_id == 1234,
              "packet: full decoded");
        check(std::abs(p.ltp - 200.5) < 1e-4 && std::abs(p.bid - 200.4) < 1e-4 && std::abs(p.ask - 200.6) < 1e-4 &&
                  p.oi == 98765.0,
              "packet: full LTP, bid, ask, OI");
        check(off == 162 && !next_v6_packet(b, off, p), "packet: end of message");
    }
    {
        auto b = ticker(13, 25012.4);
        const auto c = full(7, 10, 9.95, 10.05, 1);
        b.insert(b.end(), c.begin(), c.end());
        std::size_t off = 0;
        V6Packet p;
        int prices = 0;
        while (next_v6_packet(b, off, p)) prices += p.kind == V6PacketKind::PRICE;
        check(prices == 2, "packet: two packets in one message");
    }
    {
        auto b = header(5, 12, 2, 55);
        put_u32(b, 8, 4321);
        std::size_t off = 0;
        V6Packet p;
        check(next_v6_packet(b, off, p) && p.kind == V6PacketKind::OI && p.oi == 4321.0, "packet: OI packet");
    }
    {
        auto b = full(9, 1, 1, 1, 1);
        b.resize(100);  // Declared 162, only 100 bytes.
        std::size_t off = 0;
        V6Packet p;
        check(next_v6_packet(b, off, p) && p.kind == V6PacketKind::MALFORMED && off == b.size(),
              "packet: truncated is MALFORMED and ends the message");
        auto d = header(50, 10, 0, 0);
        d[8] = 7;
        off = 0;
        check(next_v6_packet(d, off, p) && p.kind == V6PacketKind::DISCONNECT && p.oi == 7.0, "packet: disconnect");
    }
}

// ---------------------------------------------------------------------------
// Fake host: scripted frames by IST time; the fake clock drives both.
// ---------------------------------------------------------------------------

class FakeHost final : public V6Host {
  public:
    FakeHost(FakeEnvironment& env, std::int64_t start_ms) : env_{env}, start_ms_{start_ms} {}

    std::variant<WinDhanFeedTransport::Credentials, DrillCredentialFailure> take_feed_credentials() noexcept override
    {
        ++feed_credential_reads;
        return WinDhanFeedTransport::Credentials{std::move(*Credential::create("SYNCID1")),
                                                 std::move(*Credential::create("SYNFTOK2"))};
    }
    bool open_feed(const StreamConfig&, DhanVocabulary, WinDhanFeedTransport::Credentials,
                   std::span<const DhanFeedSubscription> subscriptions) noexcept override
    {
        subs.assign(subscriptions.begin(), subscriptions.end());
        opened = true;
        return true;
    }
    std::optional<DhanFeedFrame> poll_feed() noexcept override
    {
        if (script.empty() || script.front().first > ist_ms()) {
            return std::nullopt;
        }
        DhanFeedFrame f = std::move(script.front().second);
        script.pop_front();
        if (on_frame) on_frame(*this);
        return f;
    }
    void close_feed() noexcept override { closed = true; }
    std::int64_t ist_ms() noexcept override { return start_ms_ + env_.fake_clock.elapsed().count(); }
    void idle() noexcept override { env_.fake_clock.advance(script.empty() ? milliseconds{100} : milliseconds{1}); }

    void at(std::int64_t ms, std::vector<std::uint8_t> bytes)
    {
        script.emplace_back(ms, DhanFeedFrame{DhanFeedFrameKind::PACKET, std::move(bytes)});
    }

    std::deque<std::pair<std::int64_t, DhanFeedFrame>> script;
    std::vector<DhanFeedSubscription> subs;
    std::function<void(FakeHost&)> on_frame;
    int feed_credential_reads{0};
    bool opened{false};
    bool closed{false};

  private:
    FakeEnvironment& env_;
    std::int64_t start_ms_;
};

std::int64_t ist(int h, int m, int s) { return ((h * 60LL + m) * 60 + s) * 1000; }

// Trivial pool (every value -100): any finite feature scores 1.0, so each signal is confident.
std::string v6_config()
{
    std::string t = "window_s 60\npoints 30\ncooldown_s 120\nentry_from 0930\nentry_to 1500\nitm_steps 1\n"
                    "strike_step 50\nput_lots 1\ncall_lots 1\nmax_losers_per_day 2\ncut 0.5\n";
    for (const char* f : v6::feature_names) t += std::string("pool ") + f + " -100 -100 -100\n";
    return t;
}

std::vector<std::string> v6_common()
{
    return {"--tick-size=0.05", "--dhan-master=syn/dhan.csv", "--xts-master=syn/xts.csv",
            "--spot-file=syn/health.json", "--ltp-file=syn/ltp.json", "--state-file=syn/state.json",
            "--v6-config=syn/v6.txt", "--exit-time=10:30"};
}

std::vector<std::string> v6_live()
{
    std::vector<std::string> a = v6_common();
    for (const std::string& s : {std::string{"--execute-v6"}, std::string{"--auth-id=GATE-SYN-089"},
                                 "--rest-base-uri=" + std::string{base_uri}, std::string{"--session-path=/s"},
                                 std::string{"--orders-path=/o"}, std::string{"--place-path=/p"},
                                 std::string{"--cancel-path=/c"}}) {
        a.push_back(s);
    }
    return a;
}

void set_feed_config(FakeEnvironment& env)
{
    env.config.set(std::string{key_dhan_feed_uri}, "wss://feed.example.com/synth?version=2");
    env.config.set(std::string{key_dhan_auth_token_parameter}, "tk");
    env.config.set(std::string{key_dhan_auth_client_parameter}, "cid");
    env.config.set(std::string{key_dhan_code_ticker}, "15");
    env.config.set(std::string{key_dhan_code_quote}, "17");
    env.config.set(std::string{key_dhan_code_full}, "21");
    env.config.set(std::string{key_dhan_field_request_code}, "RC");
    env.config.set(std::string{key_dhan_field_instrument_count}, "IC");
    env.config.set(std::string{key_dhan_field_instrument_list}, "IL");
    env.config.set(std::string{key_dhan_field_exchange_segment}, "ES");
    env.config.set(std::string{key_dhan_field_security_id}, "SI");
    env.config.set(std::string{key_dhan_security_id_format}, "string");
    env.config.set(std::string{key_dhan_batch_max}, "100");
    env.config.set(std::string{key_dhan_segments}, "0:IDX_I,2:NSE_FNO");
}

int run_v6(FakeEnvironment& env, FakeHost& host, const std::vector<std::string>& args)
{
    const std::vector<std::string_view> views{args.begin(), args.end()};
    return run_v6_cli(views, env, host);
}

// From 10:00:00 every 0.5 s: index flat at 25012.40 to 10:01:10, then up 1 pt per
// 0.5 s (signal near 25042 -> ATM 25050 -> CALL 25000). The 25000 CE quotes
// 200.00 / 200.10 until `drop_at`, then 184.00 / 184.10 (below the 10 pt stop).
// Other strikes quote 100 with OI, every second.
void script_day(FakeEnvironment& env, FakeHost& host, std::int64_t drop_at)
{
    const auto ce = static_cast<std::uint32_t>(dhan_id(25000, true));
    for (std::int64_t t = ist(10, 0, 0); t <= ist(10, 6, 0); t += 500) {
        const double up = t <= ist(10, 1, 10) ? 0.0 : std::min(37.6, static_cast<double>(t - ist(10, 1, 10)) / 500.0);
        host.at(t, ticker(13, 25012.4 + up));
        if ((t / 500) % 2 == 0) {
            for (int k = 24700; k <= 25300; k += 50) {
                for (const bool c : {true, false}) {
                    const auto sid = static_cast<std::uint32_t>(dhan_id(k, c));
                    if (sid == ce) continue;
                    host.at(t, full(sid, 100, 99.95, 100.05, 50000 + static_cast<std::uint32_t>(t / 1000 % 997)));
                }
            }
            const bool dropped = t >= drop_at;
            host.at(t, full(ce, dropped ? 184.0 : 200.0, dropped ? 184.0 : 200.0, dropped ? 184.1 : 200.1, 60000));
        }
    }
    host.on_frame = [&env, drop_at](FakeHost& h) {
        env.venue.price[xts_id(25000, true)] = h.ist_ms() >= drop_at ? 18400 : 20010;
    };
}

void check_no_secrets(const FakeEnvironment& env, std::string_view what)
{
    const std::string all = env.all_output();
    check(!contains(all, token_value) && !contains(all, cred_a) && !contains(all, cred_b) &&
              !contains(all, "SYNCID1") && !contains(all, "SYNFTOK2") && !contains(all, "GATE-SYN-089") &&
              !contains(all, "SG98765") && !contains(all, "7001") && !contains(all, "example.com"),
          std::string{what} + ": no credential, token, auth id, tag, order id, or host printed");
}

void test_cli_and_dry_run()
{
    {
        FakeEnvironment env;
        FakeHost host{env, ist(10, 0, 0)};
        env.files["syn/v6.txt"] = v6_config();
        std::vector<std::string> a = v6_common();
        a.push_back("--dry-run");
        a.push_back("--side=CALL");
        check(run_v6(env, host, a) == condor_exit_refused, "cli: --side is refused (the signal decides)");
    }
    {
        FakeEnvironment env;
        FakeHost host{env, ist(10, 0, 0)};
        std::vector<std::string> a = v6_common();
        a.erase(std::remove(a.begin(), a.end(), std::string{"--v6-config=syn/v6.txt"}), a.end());
        a.push_back("--dry-run");
        check(run_v6(env, host, a) == condor_exit_refused, "cli: --v6-config is required");
    }
    {
        FakeEnvironment env;
        FakeHost host{env, ist(10, 0, 0)};
        env.files["syn/v6.txt"] = v6_config() + "typo 1\n";
        std::vector<std::string> a = v6_common();
        a.push_back("--dry-run");
        check(run_v6(env, host, a) == condor_exit_setup_failed, "cli: a bad V6 config stops the start");
    }
    {
        FakeEnvironment env;
        FakeHost host{env, ist(10, 0, 0)};
        env.files["syn/v6.txt"] = v6_config();
        std::vector<std::string> a = v6_common();
        a.push_back("--dry-run");
        const int code = run_v6(env, host, a);
        check(code == condor_exit_pass, "dry run: passes");
        check(contains(env.all_output(), "v6 plan run=DRY_RUN expiry=2026-10-08 dte=1") &&
                  contains(env.all_output(), "instruments=50") && contains(env.all_output(), "product_in_orders=YES"),
              "dry run: plan with expiry, dte, 25 strikes x 2");
        check(env.credential_reads == 0 && host.feed_credential_reads == 0 && !host.opened && env.venue.requests.empty(),
              "dry run: no credential, no feed, no request");
    }
    {
        FakeEnvironment env;
        FakeHost host{env, ist(10, 0, 0)};
        env.files["syn/v6.txt"] = v6_config();
        env.files["syn/state.json"] = R"({"phase":"HOLDING"})";
        set_feed_config(env);
        check(run_v6(env, host, v6_live()) == condor_exit_refused && env.venue.requests.empty(),
              "cli: an open state file blocks the day");
    }
}

void test_shadow_day()
{
    FakeEnvironment env;
    env.start_minute = 10 * 60;
    FakeHost host{env, ist(10, 0, 0)};
    env.files["syn/v6.txt"] = v6_config();
    set_feed_config(env);
    script_day(env, host, ist(10, 2, 0));
    std::vector<std::string> a = v6_common();
    a.push_back("--shadow");
    const int code = run_v6(env, host, a);
    check(code == condor_exit_pass, "shadow: day done");
    if (code != condor_exit_pass) std::printf("%s", env.all_output().c_str());
    check(host.opened && host.subs.size() == 2 && host.subs[0].mode == DhanFeedMode::TICKER &&
              host.subs[1].mode == DhanFeedMode::FULL && host.subs[1].instruments.size() == 50,
          "shadow: one feed, index TICKER + 50 options FULL");
    check(contains(env.all_output(), "v6 signal side=CALL") && contains(env.all_output(), "strike=25000") &&
              contains(env.all_output(), "take=YES"),
          "shadow: CALL ITM1 signal logged");
    check(env.venue.requests.empty() && env.credential_reads == 0, "shadow: no REST credential, no request");
    check(host.closed, "shadow: feed closed at the end");
    check_no_secrets(env, "shadow");
}

void test_live_day()
{
    FakeEnvironment env;
    env.start_minute = 10 * 60;
    FakeHost host{env, ist(10, 0, 0)};
    env.files["syn/v6.txt"] = v6_config();
    set_feed_config(env);
    script_day(env, host, ist(10, 2, 0));
    const int code = run_v6(env, host, v6_live());
    const std::string all = env.all_output();
    check(code == condor_exit_pass, "live: day done, exit 0");
    check(contains(all, "v6 entry result=SENT refusal=NONE"), "live: entry sent on the signal");
    int buys = 0;
    int sells = 0;
    for (const auto& o : env.venue.orders) {
        if (o.ins == xts_id(25000, true)) (o.buy ? buys : sells) += 1;
    }
    check(buys == 1 && sells >= 1 && env.venue.net(xts_id(25000, true)) == 0, "live: one BUY, SELL, flat at the venue");
    check(!env.venue.orders.empty() && env.venue.orders[0].qty == 65, "live: call lots 1 -> qty 65");
    check(!env.venue.orders.empty() && env.venue.orders[0].limit == 20060, "live: BUY at ask 200.10 + 0.50");
    check(contains(all, "v6 trade_closed") && contains(all, "sign=LOSS") && contains(all, "losers_today=1"),
          "live: stop exit counted as a loser");
    check(contains(env.state(), "FLAT"), "live: state file FLAT at the end");
    check(std::count_if(env.venue.requests.begin(), env.venue.requests.end(),
                        [](const std::string& r) { return r == "itm_session"; }) == 1,
          "live: one login for the day");
    check_no_secrets(env, "live");
    const auto pos = all.find("tick_to_order_us=");
    check(pos != std::string::npos, "live: tick -> order latency logged");
    if (pos != std::string::npos) {
        const long us = std::stol(all.substr(pos + 17));
        std::printf("test_v6_live: tick_to_order_us=%ld (fake transport)\n", us);
        check(us < 5000, "live: tick -> order under 5 ms in process");
    }
    if (code != condor_exit_pass) {
        std::printf("%s", all.c_str());
    }
}

// Strategy P&L page controls. Index up from 10:01:10 (CALL 25000 at about 10:01:25),
// flat at 25050 to 10:03:00, then down 1 pt per 0.5 s (PUT 25050 at about 10:03:15).
// Options quote as in script_day (25000 CE 200.00 / 200.10, others 100), no stop hit.
void script_two_signals(FakeEnvironment& env, FakeHost& host, std::function<void(FakeHost&)> extra)
{
    const auto ce = static_cast<std::uint32_t>(dhan_id(25000, true));
    for (std::int64_t t = ist(10, 0, 0); t <= ist(10, 6, 0); t += 500) {
        double spot = 25012.4;
        if (t > ist(10, 1, 10)) spot += std::min(37.6, static_cast<double>(t - ist(10, 1, 10)) / 500.0);
        if (t > ist(10, 3, 0)) spot -= std::min(40.0, static_cast<double>(t - ist(10, 3, 0)) / 500.0);
        host.at(t, ticker(13, spot));
        if ((t / 500) % 2 == 0) {
            for (int k = 24700; k <= 25300; k += 50) {
                for (const bool c : {true, false}) {
                    const auto sid = static_cast<std::uint32_t>(dhan_id(k, c));
                    if (sid == ce) continue;
                    host.at(t, full(sid, 100, 99.95, 100.05, 50000 + static_cast<std::uint32_t>(t / 1000 % 997)));
                }
            }
            host.at(t, full(ce, 200.0, 200.0, 200.1, 60000));
        }
    }
    host.on_frame = [&env, extra](FakeHost& h) {
        env.venue.price[xts_id(25000, true)] = 20010;
        env.venue.price[xts_id(25050, false)] = 10005;
        if (extra) extra(h);
    };
}

int buys_of(const FakeEnvironment& env, std::uint64_t ins)
{
    return static_cast<int>(std::count_if(env.venue.orders.begin(), env.venue.orders.end(),
                                          [ins](const auto& o) { return o.ins == ins && o.buy; }));
}

void test_page_controls()
{
    {
        // Exit button while HOLDING: the CALL is sold at once, the file is marked handled, and V6
        // keeps trading (the PUT signal later is sent).
        FakeEnvironment env;
        env.start_minute = 10 * 60;
        FakeHost host{env, ist(10, 0, 0)};
        env.files["syn/v6.txt"] = v6_config();
        set_feed_config(env);
        env.config.set(std::string{key_run_kill_file}, "syn/run_kill.json");
        bool written = false;
        script_two_signals(env, host, [&env, &written](FakeHost& h) {
            if (!written && h.ist_ms() >= ist(10, 2, 0)) {
                written = true;
                env.files["syn/run_kill.json"] = R"({"date": "2026-10-07", "reason": "OWNER_PAGE_EXIT", "utc_ns": 1})";
            }
        });
        const int code = run_v6(env, host, v6_live());
        const std::string all = env.all_output();
        check(code == condor_exit_pass, "page exit: day done, exit 0");
        check(contains(all, "v6 page_exit phase=HOLDING"), "page exit: acted on while holding");
        check(env.venue.net(xts_id(25000, true)) == 0 && buys_of(env, xts_id(25000, true)) == 1,
              "page exit: CALL bought once and sold");
        check(contains(env.files["syn/run_kill.json"], "handled"), "page exit: file marked handled");
        check(buys_of(env, xts_id(25050, false)) == 1 && env.venue.net(xts_id(25050, false)) == 0,
              "page exit: V6 kept trading (PUT entry after the exit, flat at the end)");
        check(!contains(all, "reason=RUN_KILL option=PUT"), "page exit: the later entry is not refused");
        std::set<std::string> runs;
        for (const auto& o : env.venue.orders) runs.insert(o.tag.substr(0, o.tag.size() - 2));
        check(runs.size() == 2, "page exit: one order tag run per trade (one row each on the P&L page)");
        check_no_secrets(env, "page exit");
        if (code != condor_exit_pass) std::printf("%s", all.c_str());
    }
    {
        // STOP (pause file dated today) at the first signal, START (file removed) at 10:02:00.
        FakeEnvironment env;
        env.start_minute = 10 * 60;
        FakeHost host{env, ist(10, 0, 0)};
        env.files["syn/v6.txt"] = v6_config();
        env.files["syn/pause.json"] = R"({"date": "2026-10-07", "by": "operator page"})";
        set_feed_config(env);
        script_two_signals(env, host, [&env](FakeHost& h) {
            if (h.ist_ms() >= ist(10, 2, 0)) env.files.erase("syn/pause.json");
        });
        std::vector<std::string> a = v6_live();
        a.push_back("--v6-pause-file=syn/pause.json");
        const int code = run_v6(env, host, a);
        const std::string all = env.all_output();
        check(code == condor_exit_pass, "pause: day done, exit 0");
        check(contains(all, "v6 entries=PAUSED") && contains(all, "v6 entry refused=PAUSED"),
              "pause: signal while stopped is logged, not sent");
        check(buys_of(env, xts_id(25000, true)) == 0, "pause: no CALL order while stopped");
        check(contains(all, "v6 entries=RESUMED") && buys_of(env, xts_id(25050, false)) == 1,
              "pause: START resumes (PUT entry sent)");
        check(contains(all, "paused="), "pause: status line carries the paused flag");
        check_no_secrets(env, "pause");
        if (code != condor_exit_pass) std::printf("%s", all.c_str());
    }
}

// ---------------------------------------------------------------------------
// Expiry rule (run date = master expiry 2026-10-08, dte 0). From 12:58:00: index 25012.40;
// `fast` adds a scalp ramp at 12:59:10 (+37.6 -> CALL 25000). From 13:00:00 the index rises
// 0.2 pt/s (to 25120 / 25112.40): the call wall 25100 CE (most OI above) breaks at 25110 -> ITM1 25050 CE.
// 25050 CE quotes 150.00 / 150.10, 135.00 / 135.10 from `drop_at` (-15: past the scalp stop,
// inside the expiry stop of 20). Put wall 24950 PE (logged only).
// ---------------------------------------------------------------------------

void script_expiry(FakeEnvironment& env, FakeHost& host, bool fast, std::int64_t drop_at)
{
    const auto ce = static_cast<std::uint32_t>(dhan_id(25000, true));
    const auto itm2 = static_cast<std::uint32_t>(dhan_id(25050, true));
    for (std::int64_t t = ist(12, 58, 0); t <= ist(13, 31, 0); t += 500) {
        double spot = 25012.4;
        if (fast && t > ist(12, 59, 10)) spot += std::min(37.6, static_cast<double>(t - ist(12, 59, 10)) / 500.0);
        if (t > ist(13, 0, 0)) spot += std::min(fast ? 70.0 : 100.0, 0.2 * static_cast<double>(t - ist(13, 0, 0)) / 1000.0);
        host.at(t, ticker(13, spot));
        if ((t / 500) % 2 == 0) {
            for (int k = 24700; k <= 25300; k += 50) {
                for (const bool c : {true, false}) {
                    const auto sid = static_cast<std::uint32_t>(dhan_id(k, c));
                    if (sid == ce || sid == itm2) continue;
                    const std::uint32_t oi = (k == 25100 && c) ? 900000 : (k == 24950 && !c) ? 800000 : 50000;
                    host.at(t, full(sid, 100, 99.95, 100.05, oi));
                }
            }
            host.at(t, full(ce, 200.0, 200.0, 200.1, 60000));
            const bool dropped = t >= drop_at;
            host.at(t, full(itm2, dropped ? 135.0 : 150.0, dropped ? 135.0 : 150.0, dropped ? 135.1 : 150.1, 70000));
        }
    }
    host.on_frame = [&env, drop_at](FakeHost& h) {
        env.venue.price[xts_id(25000, true)] = 20010;
        env.venue.price[xts_id(25050, true)] = h.ist_ms() >= drop_at ? 13510 : 15010;
    };
}

std::vector<std::string> v6_expiry_args(std::string_view mode)
{
    std::vector<std::string> a = v6_live();
    std::replace(a.begin(), a.end(), std::string{"--exit-time=10:30"}, std::string{"--exit-time=13:30"});
    a.push_back("--expiry-rule=" + std::string{mode});
    return a;
}

void test_expiry_rule()
{
    {
        FakeEnvironment env;
        env.date = "2026-10-08";
        env.start_minute = 12 * 60 + 58;
        FakeHost host{env, ist(12, 58, 0)};
        env.files["syn/v6.txt"] = v6_config();
        set_feed_config(env);
        script_expiry(env, host, false, ist(13, 15, 0));
        const int code = run_v6(env, host, v6_expiry_args("live"));
        const std::string all = env.all_output();
        check(code == condor_exit_pass, "expiry live: day done, exit 0");
        check(contains(all, "dte=0") && contains(all, "expiry_rule=LIVE"), "expiry live: plan says dte 0, rule LIVE");
        check(contains(all, "v6 expiry wall") && contains(all, "call_wall=25100") && contains(all, "put_wall=24950") &&
                  contains(all, "orders=LIVE"),
              "expiry live: walls read at 13:00 (most OI above / below the index)");
        check(contains(all, "v6 expiry break") && contains(all, "strike=25050") && contains(all, "result=SENT"),
              "expiry live: break of 25100 + 10 buys ITM1 25050 CE");
        check(buys_of(env, xts_id(25050, true)) == 1 && !env.venue.orders.empty() && env.venue.orders[0].qty == 65,
              "expiry live: one BUY of 1 lot (qty 65)");
        check(env.venue.net(xts_id(25050, true)) == 0, "expiry live: sold by the end, flat at the venue");
        check(contains(all, "rule=EXPIRY") && contains(all, "sign=LOSS") && contains(all, "losers_today=0") &&
                  contains(all, "itm exit reason=EXIT_TIME") && !contains(all, "itm exit reason=STOP"),
              "expiry live: held through -15 (stop 20, not the scalp's 10), not counted as a scalp loser");
        check(!contains(all, "v6 expiry put_break") && !contains(all, "v6 entry result"),
              "expiry live: no put break, no scalp entry");
        check_no_secrets(env, "expiry live");
        if (code != condor_exit_pass) std::printf("%s", all.c_str());
    }
    {
        // Log mode on a live run: the break is logged, no order.
        FakeEnvironment env;
        env.date = "2026-10-08";
        env.start_minute = 12 * 60 + 58;
        FakeHost host{env, ist(12, 58, 0)};
        env.files["syn/v6.txt"] = v6_config();
        set_feed_config(env);
        script_expiry(env, host, false, ist(23, 0, 0));
        const int code = run_v6(env, host, v6_expiry_args("log"));
        const std::string all = env.all_output();
        check(code == condor_exit_pass && contains(all, "expiry_rule=LOG"), "expiry log: plan says LOG");
        check(contains(all, "v6 expiry break") && contains(all, "result=LOGGED"), "expiry log: break logged");
        check(buys_of(env, xts_id(25050, true)) == 0, "expiry log: no order");
        if (code != condor_exit_pass) std::printf("%s", all.c_str());
    }
    {
        // Not expiry day (dte 1): the rule is inactive.
        FakeEnvironment env;
        env.start_minute = 12 * 60 + 58;
        FakeHost host{env, ist(12, 58, 0)};
        env.files["syn/v6.txt"] = v6_config();
        set_feed_config(env);
        script_expiry(env, host, false, ist(23, 0, 0));
        const int code = run_v6(env, host, v6_expiry_args("live"));
        const std::string all = env.all_output();
        check(code == condor_exit_pass && contains(all, "expiry_rule=INACTIVE_NOT_EXPIRY"), "expiry dte 1: plan says INACTIVE");
        check(!contains(all, "v6 expiry") && buys_of(env, xts_id(25050, true)) == 0, "expiry dte 1: no wall, no order");
        if (code != condor_exit_pass) std::printf("%s", all.c_str());
    }
    {
        // A scalp is open at the break: the expiry entry waits and goes in once the scalp is out.
        FakeEnvironment env;
        env.date = "2026-10-08";
        env.start_minute = 12 * 60 + 58;
        FakeHost host{env, ist(12, 58, 0)};
        env.files["syn/v6.txt"] = v6_config();
        set_feed_config(env);
        script_expiry(env, host, true, ist(23, 0, 0));
        const int code = run_v6(env, host, v6_expiry_args("live"));
        const std::string all = env.all_output();
        check(code == condor_exit_pass, "expiry wait: day done, exit 0");
        const auto wait = all.find("result=WAIT_SCALP_OPEN");
        const auto scalp_out = all.find("rule=SCALP");
        const auto sent = all.find("result=SENT", wait == std::string::npos ? 0 : wait);
        check(buys_of(env, xts_id(25000, true)) == 1 && wait != std::string::npos, "expiry wait: scalp open at the break -> WAIT");
        check(scalp_out != std::string::npos && sent != std::string::npos && scalp_out < sent &&
                  buys_of(env, xts_id(25050, true)) == 1,
              "expiry wait: expiry entry sent after the scalp closed");
        check(env.venue.net(xts_id(25050, true)) == 0 && env.venue.net(xts_id(25000, true)) == 0, "expiry wait: flat at the end");
        if (code != condor_exit_pass || buys_of(env, xts_id(25050, true)) != 1) std::printf("%s", all.c_str());
    }
    {
        FakeEnvironment env;
        FakeHost host{env, ist(10, 0, 0)};
        env.files["syn/v6.txt"] = v6_config();
        std::vector<std::string> a = v6_common();
        a.push_back("--dry-run");
        a.push_back("--expiry-rule=maybe");
        check(run_v6(env, host, a) == condor_exit_refused, "cli: a bad --expiry-rule value is refused");
    }
}

// ---------------------------------------------------------------------------
// Signal engine
// ---------------------------------------------------------------------------

std::int64_t at(int h, int m, int s, int ms = 0) { return ((h * 60LL + m) * 60 + s) * 1000 + ms; }

std::string engine_config(const std::string& extra = "")
{
    std::string t = "window_s 60\npoints 30\ncooldown_s 120\nentry_from 0930\nentry_to 1500\nexit_time 1515\n"
                    "itm_steps 1\nstrike_step 50\nput_lots 1\ncall_lots 2\nlot_size 65\nmax_losers_per_day 2\n"
                    "stop_pts 10\ntrail_arm_pts 15\ntrail_pts 10\ntarget_pts 0\nmax_hold_s 900\ncut 0.5\n";
    for (const char* f : v6::feature_names) t += std::string("pool ") + f + " -2 -1 0 1 2\n";
    return t + extra;
}

std::vector<v6::Instrument> engine_universe(int atm)
{
    std::vector<v6::Instrument> u;
    std::int32_t id = 100;
    for (int k = atm - 500; k <= atm + 500; k += 50) {
        u.push_back({k, true, id++});
        u.push_back({k, false, id++});
    }
    return u;
}

std::vector<v6::Signal> ramp(v6::SignalEngine& e, std::int64_t start, double from, double rise, int ramp_ms)
{
    std::vector<v6::Signal> out;
    for (std::int64_t t = at(9, 15, 0); t < start; t += 1000) {
        if (auto s = e.on_index(t, from)) out.push_back(*s);
    }
    for (int ms = 0; ms <= ramp_ms; ms += 500) {
        if (auto s = e.on_index(start + ms, from + rise * ms / ramp_ms)) out.push_back(*s);
    }
    for (int ms = 500; ms <= 5000; ms += 100) {
        if (auto s = e.on_timer(start + ramp_ms + ms)) out.push_back(*s);
    }
    return out;
}

void test_engine()
{
    std::string err;
    const auto cfg = v6::parse_config(engine_config(), err);
    check(cfg.has_value(), "engine config: parses");
    check(!v6::parse_config(engine_config("typo_key 1\n"), err), "engine config: unknown key rejected");
    check(!v6::parse_config(engine_config("put_lots 4\n"), err), "engine config: more than 3 lots rejected");
    check(!v6::parse_config("window_s 60\ncut 0.5\n", err), "engine config: missing pool rejected");
    if (!cfg) return;
    {
        v6::SignalEngine e;
        e.init(*cfg, engine_universe(23000), 3);
        v6::Features f;
        f.v = {2, 2, 2, 2, 2};
        check(e.score(f) == 1.0, "engine score: top of pool");
        const double nan = std::numeric_limits<double>::quiet_NaN();
        f.v = {nan, nan, nan, nan, nan};
        check(std::abs(e.score(f) - 0.6) < 1e-12, "engine score: NaN -> pool median");
    }
    {
        v6::SignalEngine e;
        e.init(*cfg, engine_universe(23000), 3);
        const auto s = ramp(e, at(9, 35, 0), 22990, 31, 10'000);
        check(s.size() == 1 && s[0].dir == 1 && s[0].strike == 22950 && s[0].lots == 2, "engine: CALL ITM1, 2 lots");
    }
    {
        v6::SignalEngine e;
        e.init(*cfg, engine_universe(23000), 3);
        check(ramp(e, at(9, 35, 0), 23000, -29.95, 10'000).empty(), "engine: below threshold");
    }
    {
        v6::SignalEngine e;
        e.init(*cfg, engine_universe(23000), 3);
        const auto s = ramp(e, at(9, 35, 0), 23000, -35, 5'000);
        check(s.size() == 1 && s[0].dir == -1 && s[0].strike == 23000 && s[0].lots == 1, "engine: PUT ITM1, 1 lot");
    }
    {
        v6::SignalEngine e;
        e.init(*cfg, engine_universe(23000), 3);
        check(ramp(e, at(9, 27, 0), 23000, 40, 5'000).empty(), "engine: nothing before 09:30");
    }
    {
        v6::SignalEngine e;
        e.init(*cfg, engine_universe(23000), 3);
        e.set_busy(true);
        const auto s = ramp(e, at(9, 35, 0), 23000, 35, 5'000);
        check(s.size() == 1 && !s[0].take, "engine: no take while busy");
        e.on_trade_closed(-1);
        e.on_trade_closed(-1);
        e.on_trade_closed(0);
        check(e.losers() == 3, "engine: losers counted");
    }
}

}  // namespace

int main()
{
    test_packets();
    test_engine();
    test_cli_and_dry_run();
    test_shadow_day();
    test_live_day();
    test_page_controls();
    test_expiry_rule();
    return lt_test::finish("test_v6_live");
}
