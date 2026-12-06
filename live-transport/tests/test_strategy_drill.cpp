// The 1-lot short option strategy drill at its offline boundaries (LIVE-TR-005;
// core TPLAT-082 section 2; ADR-0005 H4-H10):
// - the envelope (stop loss, time limit, slippage), at and just past each limit;
// - command-line parsing, the guard, and the mutually exclusive instrument
//   sources;
// - the injected LT_STRATEGY_* vocabulary (no LT_CANARY_ key is read);
// - feed packet reading with the core wire hypotheses;
// - the fail-closed latch;
// - the sequence against an in-memory REST port and a scripted feed on a fake
//   clock: PASS on the time limit and on the stop, the time limit counted from
//   the entry submission, an unfilled entry (FAIL), a partial entry (squared
//   off, MANUAL_ACTION_REQUIRED), an exit unfilled in the window (left
//   working), a lost or stale feed, an uncertain or refused placement, and a
//   plan outside the envelope;
// - the command-line driver with both instrument sources: a refused guard or
//   envelope reads no file and no credential and creates no transport, and
//   nothing outside the H10 allow-list is printed.
// No socket is opened and no request reaches a network stack. Hosts are RFC
// 2606 reserved names; every credential, field name, status, code, master
// row, and value is synthetic, none is a venue's.

#include "test_support.hpp"

#include <live_transport/strategy_drill.hpp>

#include <bit>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

using namespace live_transport;
using namespace trading_platform::adapters;
using lt_test::check;
using std::chrono::milliseconds;

namespace {

// Synthetic values. None is a real credential, name, code, or endpoint.
constexpr std::string_view base_uri = "https://api.example.com/v1";
constexpr std::string_view feed_uri = "wss://feed.example.net/ws";
constexpr std::string_view session_path = "/s/login";
constexpr std::string_view orders_path = "/s/book";
constexpr std::string_view place_path = "/s/put";
constexpr std::string_view cancel_path = "/s/pull";
constexpr std::string_view gate_id = "GATE-SYNTH-82";
constexpr std::string_view cred_a = "SYNAPPK1";
constexpr std::string_view cred_b = "SYNSECR2";
constexpr std::uint64_t tag_seed = 98765;
constexpr std::string_view entry_tag = "SG98765";
constexpr std::string_view exit_tag = "SG98766";
constexpr std::string_view session_ok = R"({"result":{"tok":"TOKSYN9"}})";
constexpr std::uint8_t segment = 2;
constexpr std::int32_t security = 502;
constexpr std::uint64_t xts_id = 9002;
constexpr std::uint64_t tick = 5;  // 0.05

std::vector<std::string_view> view_of(const std::vector<std::string>& args)
{
    return {args.begin(), args.end()};
}

bool contains(std::string_view haystack, std::string_view needle)
{
    return haystack.find(needle) != std::string_view::npos;
}

// ---------------------------------------------------------------------------
// Feed packets (core dhan_feed_wire layout)
// ---------------------------------------------------------------------------

void put_u32(std::vector<std::uint8_t>& b, std::size_t at, std::uint32_t v)
{
    for (std::size_t i = 0; i < 4; ++i) {
        b[at + i] = static_cast<std::uint8_t>(v >> (8 * i));
    }
}

void put_price(std::vector<std::uint8_t>& b, std::size_t at, double rupees)
{
    put_u32(b, at, std::bit_cast<std::uint32_t>(static_cast<float>(rupees)));
}

std::vector<std::uint8_t> full_packet(std::uint64_t bid_paise, std::uint64_t ask_paise,
                                      std::uint8_t seg = segment, std::int32_t sec = security,
                                      std::size_t size = 162, std::uint16_t length = 162)
{
    std::vector<std::uint8_t> b(size, 0);
    b[0] = 8;  // Full
    b[1] = static_cast<std::uint8_t>(length & 0xFF);
    b[2] = static_cast<std::uint8_t>(length >> 8);
    b[3] = seg;
    put_u32(b, 4, static_cast<std::uint32_t>(sec));
    if (size >= 162) {
        put_price(b, 8, static_cast<double>(bid_paise) / 100.0);
        put_price(b, 62 + 12, static_cast<double>(bid_paise) / 100.0);
        put_price(b, 62 + 16, static_cast<double>(ask_paise) / 100.0);
    }
    return b;
}

// ---------------------------------------------------------------------------
// Configuration
// ---------------------------------------------------------------------------

void set_session_vocabulary(MapConfigSource& source)
{
    source.set(std::string{key_drill_session_app_key_field}, "fa");
    source.set(std::string{key_drill_session_secret_field}, "fs");
    source.set(std::string{key_drill_token_path}, "result.tok");
    source.set(std::string{key_drill_auth_header}, "X-Synth-Auth");
    source.set(std::string{key_drill_orders_array_path}, "result");
}

void set_strategy_vocabulary(MapConfigSource& source)
{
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
}

void set_master_formats(MapConfigSource& source)
{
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
    MapConfigSource source = lt_test::synthetic_dhan_source();
    lt_test::set_recommended_limits(source);
    set_session_vocabulary(source);
    set_strategy_vocabulary(source);
    set_master_formats(source);
    return source;
}

StrategyVocabulary vocabulary()
{
    MapConfigSource source;
    set_strategy_vocabulary(source);
    return std::get<StrategyVocabulary>(load_strategy_vocabulary(source));
}

DrillRestVocabulary session_vocabulary()
{
    MapConfigSource source;
    set_session_vocabulary(source);
    return std::get<DrillRestVocabulary>(load_drill_rest_vocabulary(source));
}

StrategyPlan plan(std::uint32_t time_limit_s = 60)
{
    StrategyPlan p;
    p.session_target = std::string{base_uri} + std::string{session_path};
    p.orders_target = std::string{base_uri} + std::string{orders_path};
    p.place_target = std::string{base_uri} + std::string{place_path};
    p.cancel_target = std::string{base_uri} + std::string{cancel_path};
    p.session_vocabulary = session_vocabulary();
    p.vocabulary = vocabulary();
    p.instrument = StrategyInstrument{xts_id, security, strategy_lot_size, tick};
    p.envelope = StrategyEnvelope{1000, std::chrono::seconds{time_limit_s}, 20};
    p.entry_tag = std::string{entry_tag};
    p.exit_tag = std::string{exit_tag};
    return p;
}

DrillRestCredentials rest_credentials()
{
    return DrillRestCredentials{std::move(*Credential::create(std::string{cred_a})),
                                std::move(*Credential::create(std::string{cred_b}))};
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

// A feed on the fake clock: CONNECTED on the first poll, then one Full packet
// of the current quote every `period`. Scheduled changes (times from the open)
// change the quote, stop the packets (silence), or drop the connection.
class ScriptFeed final : public DhanFeedTransportPort {
  public:
    explicit ScriptFeed(FakeClock& clock) : clock_{clock} {}

    DhanFeedOpenStatus open(const DhanFeedSubscription& subscription) noexcept override
    {
        ++opens;
        opened_with = subscription;
        opened_at_ = clock_.now();
        next_ = opened_at_;
        return open_status;
    }

    std::optional<DhanFeedFrame> poll() noexcept override
    {
        if (closed_ || opens == 0 || !connect) {
            return std::nullopt;
        }
        if (!connected_sent_) {
            connected_sent_ = true;
            return DhanFeedFrame{DhanFeedFrameKind::CONNECTED, {}};
        }
        const auto now = clock_.now();
        if (disconnect_at && now >= opened_at_ + *disconnect_at) {
            if (!disconnected_sent_) {
                disconnected_sent_ = true;
                return DhanFeedFrame{DhanFeedFrameKind::DISCONNECTED, {}};
            }
            return std::nullopt;
        }
        if (now < next_) {
            return std::nullopt;
        }
        const milliseconds at = std::chrono::duration_cast<milliseconds>(next_ - opened_at_);
        next_ += period;
        if (silence_at && at >= *silence_at) {
            return std::nullopt;
        }
        StrategyQuote q = quote;
        for (const auto& [from, changed] : changes) {
            if (at >= from) {
                q = changed;
            }
        }
        return DhanFeedFrame{DhanFeedFrameKind::PACKET, full_packet(q.bid_paise, q.ask_paise)};
    }

    void close() noexcept override
    {
        ++closes;
        closed_ = true;
    }

    DhanFeedOpenStatus open_status{DhanFeedOpenStatus::STARTED};
    bool connect{true};
    StrategyQuote quote{10000, 10010};  // 100.00 / 100.10
    std::vector<std::pair<milliseconds, StrategyQuote>> changes;
    std::optional<milliseconds> silence_at;
    std::optional<milliseconds> disconnect_at;
    milliseconds period{200};
    std::optional<DhanFeedSubscription> opened_with;
    int opens{0};
    int closes{0};

  private:
    FakeClock& clock_;
    std::chrono::steady_clock::time_point opened_at_{};
    std::chrono::steady_clock::time_point next_{};
    bool connected_sent_{false};
    bool disconnected_sent_{false};
    bool closed_{false};
};

std::string book_entry(std::string_view tag, std::string_view oid, std::string_view status,
                       std::uint64_t filled)
{
    return R"({"tg":")" + std::string{tag} + R"(","oid":)" + std::string{oid} + R"(,"st":")" +
           std::string{status} + R"(","fq":)" + std::to_string(filled) + "}";
}

std::string book_of(const std::vector<std::string>& entries)
{
    std::string body = R"({"result":[{"tg":"OTHER1","oid":1,"st":"S_OPEN","fq":0})";
    for (const std::string& e : entries) {
        body += "," + e;
    }
    return body + "]}";
}

// Session and placement answers are queued; the book is a function of what has
// been sent so far, so a test states the venue's behaviour, not a poll count.
class FakeRest final : public HttpTransportPort {
  public:
    explicit FakeRest(FakeClock& clock) : clock_{clock} {}

    HttpResult send(const HttpRequest& request) noexcept override
    {
        requests.push_back(request);
        clock_.advance(latency);
        if (request.operation == strategy_operation_book && book) {
            return book(*this);
        }
        std::deque<HttpResult>& queue = answers[request.operation];
        if (queue.empty()) {
            if (request.operation == strategy_operation_cancel) {
                return HttpResponse{200, {}, "{}"};
            }
            return TransportFailure::OUTCOME_UNKNOWN;
        }
        HttpResult r = queue.front();
        queue.pop_front();
        return r;
    }

    void respond(std::string_view operation, std::uint16_t status, std::string body)
    {
        answers[std::string{operation}].emplace_back(HttpResponse{status, {}, std::move(body)});
    }
    void fail(std::string_view operation, TransportFailure failure)
    {
        answers[std::string{operation}].emplace_back(failure);
    }

    [[nodiscard]] std::size_t count(std::string_view operation) const
    {
        std::size_t n = 0;
        for (const HttpRequest& r : requests) {
            n += r.operation == operation ? 1U : 0U;
        }
        return n;
    }

    [[nodiscard]] const HttpRequest* nth(std::string_view operation, std::size_t n) const
    {
        for (const HttpRequest& r : requests) {
            if (r.operation == operation && n-- == 0) {
                return &r;
            }
        }
        return nullptr;
    }

    // Book polls since the n-th placement (0 = entry, 1 = exit), this one included.
    [[nodiscard]] std::size_t polls_after_place(std::size_t n) const
    {
        std::size_t places = 0;
        std::size_t polls = 0;
        for (const HttpRequest& r : requests) {
            if (r.operation == strategy_operation_place) {
                ++places;
                polls = 0;
            } else if (r.operation == strategy_operation_book && places == n + 1) {
                ++polls;
            }
        }
        return places == n + 1 ? polls : 0;
    }

    std::function<HttpResult(const FakeRest&)> book;
    std::map<std::string, std::deque<HttpResult>, std::less<>> answers;
    std::vector<HttpRequest> requests;
    milliseconds latency{25};

  private:
    FakeClock& clock_;
};

HttpResult ok(std::string body) { return HttpResponse{200, {}, std::move(body)}; }

// The entry fills on its second poll; the exit fills on its first.
HttpResult venue_fills(const FakeRest& r)
{
    std::vector<std::string> entries;
    const std::size_t places = r.count(strategy_operation_place);
    const bool entry_filled = places >= 2 || r.polls_after_place(0) >= 2;
    entries.push_back(
        book_entry(entry_tag, "7001", entry_filled ? "S_FILL" : "S_OPEN", entry_filled ? 65 : 0));
    if (places >= 2) {
        entries.push_back(book_entry(exit_tag, "7002", "S_FILL", 65));
    }
    return ok(book_of(entries));
}

struct Run {
    FakeClock clock;
    FakeRest rest{clock};
    ScriptFeed feed{clock};
    StrategyLatch latch;

    Run()
    {
        rest.respond(strategy_operation_session, 200, std::string{session_ok});
        rest.respond(strategy_operation_place, 200, R"({"result":{"oid":7001}})");
        rest.respond(strategy_operation_place, 200, R"({"result":{"oid":7002}})");
        rest.book = venue_fills;
    }

    StrategyReport go(const StrategyPlan& p = plan())
    {
        const DrillRestCredentials credentials = rest_credentials();
        return StrategyDrill::run(p, rest, credentials, feed, clock, latch);
    }
};

const StrategyStepReport& step(const StrategyReport& r, StrategyStep s)
{
    return r.steps[static_cast<std::size_t>(s)];
}

bool step_is(const StrategyReport& r, StrategyStep s, DrillStepResult result,
             std::optional<StrategyError> error = std::nullopt)
{
    if (r.steps.size() != strategy_step_count) {
        return false;
    }
    const StrategyStepReport& x = step(r, s);
    return x.step == s && x.result == result && (!error || x.error == error);
}

// ---------------------------------------------------------------------------
// Envelope and command line
// ---------------------------------------------------------------------------

bool envelope_refused(StrategyEnvelope e, StrategyEnvelopeRefusal why)
{
    return check_strategy_envelope(e) == why;
}

void test_envelope()
{
    using std::chrono::seconds;
    check(!check_strategy_envelope(StrategyEnvelope{1000, seconds{300}, 20}),
          "envelope: upper limits");
    check(!check_strategy_envelope(StrategyEnvelope{1, seconds{1}, 1}), "envelope: lower limits");
    check(envelope_refused({1001, seconds{60}, 5}, StrategyEnvelopeRefusal::STOP_OUT_OF_RANGE),
          "envelope: stop 10.01 refused");
    check(envelope_refused({0, seconds{60}, 5}, StrategyEnvelopeRefusal::STOP_OUT_OF_RANGE),
          "envelope: stop 0 refused");
    check(
        envelope_refused({500, seconds{301}, 5}, StrategyEnvelopeRefusal::TIME_LIMIT_OUT_OF_RANGE),
        "envelope: 301 s refused");
    check(envelope_refused({500, seconds{0}, 5}, StrategyEnvelopeRefusal::TIME_LIMIT_OUT_OF_RANGE),
          "envelope: 0 s refused");
    check(envelope_refused({500, seconds{60}, 21}, StrategyEnvelopeRefusal::SLIPPAGE_OUT_OF_RANGE),
          "envelope: 21 ticks refused");
    check(envelope_refused({500, seconds{60}, 0}, StrategyEnvelopeRefusal::SLIPPAGE_OUT_OF_RANGE),
          "envelope: 0 ticks refused");
    check(strategy_lot_size == 65, "envelope: lot size is 65");
}

void test_parse_spot_json()
{
    // Valid values
    check(parse_spot_from_health_json(R"({"current_nifty_ltp": 22498.25})") == 2249825U,
          "spot_json: standard float 22498.25");
    check(parse_spot_from_health_json(R"({"current_nifty_ltp": 22500.0})") == 2250000U,
          "spot_json: .0 decimal 22500.0");
    check(parse_spot_from_health_json(R"({"current_nifty_ltp": 22500})") == 2250000U,
          "spot_json: integer 22500");
    check(parse_spot_from_health_json(R"({"current_nifty_ltp": 22498.24999})") == 2249825U,
          "spot_json: rounded up 22498.24999 -> 2249825");
    check(parse_spot_from_health_json(R"({"current_nifty_ltp": 22498.25001})") == 2249825U,
          "spot_json: rounded down 22498.25001 -> 2249825");
    check(parse_spot_from_health_json("  \n {\"current_nifty_ltp\" :  22498.25 , \"status\": \"running\"}") == 2249825U,
          "spot_json: whitespace around colon and trailing comma");

    // Invalid / malformed values
    check(!parse_spot_from_health_json(""), "spot_json: empty string");
    check(!parse_spot_from_health_json(R"({"other_key": 22498.25})"), "spot_json: missing key");
    check(!parse_spot_from_health_json(R"({"current_nifty_ltp": 0})"), "spot_json: zero price");
    check(!parse_spot_from_health_json(R"({"current_nifty_ltp": 0.0})"), "spot_json: zero float price");
    check(!parse_spot_from_health_json(R"({"current_nifty_ltp": -22498.25})"), "spot_json: negative price");
    check(!parse_spot_from_health_json(R"({"current_nifty_ltp": null})"), "spot_json: null value");
    check(!parse_spot_from_health_json(R"({"current_nifty_ltp": "22498.25"})"), "spot_json: string value");
    check(!parse_spot_from_health_json(R"({"current_nifty_ltp": 22498.25.50})"), "spot_json: multiple dots");
}

std::vector<std::string> common_args()
{
    return {"--execute-strategy",
            "--auth-id=" + std::string{gate_id},
            "--rest-base-uri=" + std::string{base_uri},
            "--session-path=" + std::string{session_path},
            "--orders-path=" + std::string{orders_path},
            "--place-path=" + std::string{place_path},
            "--cancel-path=" + std::string{cancel_path},
            "--feed-uri=" + std::string{feed_uri},
            "--option-type=CALL",
            "--stop-loss=10.00",
            "--time-limit-s=3",
            "--slippage-ticks=20",
            "--tick-size=0.05"};
}

std::vector<std::string> manual_args()
{
    std::vector<std::string> a = common_args();
    a.emplace_back("--xts-instrument-id=9002");
    a.emplace_back("--dhan-security-id=502");
    return a;
}

std::vector<std::string> master_args()
{
    std::vector<std::string> a = common_args();
    a.emplace_back("--dhan-master=synthetic/dhan_master.csv");
    a.emplace_back("--xts-master=synthetic/xts_master.csv");
    a.emplace_back("--spot-price=25080.00");
    return a;
}

std::vector<std::string> without(std::vector<std::string> args, std::string_view prefix)
{
    std::erase_if(args, [prefix](const std::string& a) { return a.starts_with(prefix); });
    return args;
}

std::vector<std::string> replaced(std::vector<std::string> args, std::string_view prefix,
                                  std::string value)
{
    for (std::string& a : args) {
        if (a.starts_with(prefix)) {
            a = std::move(value);
            break;
        }
    }
    return args;
}

std::variant<StrategyOptions, DrillArgFailure> parse(const std::vector<std::string>& args)
{
    const std::vector<std::string_view> views = view_of(args);
    return parse_strategy_arguments(views);
}

bool refused_with(const std::vector<std::string>& args, DrillArgError kind,
                  std::string_view flag = {})
{
    const auto result = parse(args);
    const auto* f = std::get_if<DrillArgFailure>(&result);
    return f != nullptr && f->kind == kind && (flag.empty() || f->flag == flag);
}

void test_arguments()
{
    {
        const auto r = parse(manual_args());
        const auto* o = std::get_if<StrategyOptions>(&r);
        check(o != nullptr && o->execute && !o->masters_mode() && o->xts_instrument_id == 9002U &&
                  o->dhan_security_id == 502U && o->option_type == OptionType::CALL &&
                  o->stop_paise == 1000U && o->time_limit_s == 3U && o->slippage_ticks == 20U &&
                  o->tick_paise == 5U,
              "args: manual source parsed");
        check(o != nullptr && o->config.get(key_dhan_feed_uri) == std::string{feed_uri} &&
                  o->config.get(key_rest_base_uri) == std::string{base_uri},
              "args: URIs passed to the configuration");
    }
    {
        const auto r = parse(master_args());
        const auto* o = std::get_if<StrategyOptions>(&r);
        check(o != nullptr && o->masters_mode() && o->spot_paise == 2508000U &&
                  o->dhan_master == std::string{"synthetic/dhan_master.csv"},
              "args: masters source parsed");
    }
    {
        std::vector<std::string> args =
            replaced(master_args(), "--spot-price", "--spot-file=synthetic/health.json");
        const auto r = parse(args);
        const auto* o = std::get_if<StrategyOptions>(&r);
        check(o != nullptr && o->masters_mode() && !o->spot_paise.has_value() &&
                  o->spot_file == std::string{"synthetic/health.json"},
              "args: spot-file parsed");
    }
    // Ratified choice 3: exactly one instrument source.
    check(refused_with(common_args(), DrillArgError::NOTHING_TO_DO), "args: no source refused");
    {
        std::vector<std::string> mixed = master_args();
        mixed.emplace_back("--xts-instrument-id=9002");
        check(refused_with(mixed, DrillArgError::INVALID_VALUE, flag_xts_instrument_id),
              "args: masters + manual id refused");
        std::vector<std::string> mixed2 = manual_args();
        mixed2.emplace_back("--spot-price=25000");
        check(refused_with(mixed2, DrillArgError::INVALID_VALUE), "args: manual + spot refused");
        std::vector<std::string> mixed3 = master_args();
        mixed3.emplace_back("--spot-file=synthetic/health.json");
        check(refused_with(mixed3, DrillArgError::INVALID_VALUE, flag_spot_file),
              "args: spot-price + spot-file refused");
        std::vector<std::string> mixed4 = manual_args();
        mixed4.emplace_back("--spot-file=synthetic/health.json");
        check(refused_with(mixed4, DrillArgError::INVALID_VALUE),
              "args: manual + spot-file refused");
    }
    check(refused_with(without(master_args(), "--spot-price"), DrillArgError::INCOMPLETE,
                       flag_spot_price),
          "args: masters without spot refused");
    check(refused_with(without(master_args(), "--xts-master"), DrillArgError::INCOMPLETE,
                       flag_xts_master),
          "args: one master refused");
    check(refused_with(without(manual_args(), "--dhan-security-id"), DrillArgError::INCOMPLETE,
                       flag_dhan_security_id),
          "args: one manual id refused");
    for (const std::string_view flag :
         {flag_feed_uri, flag_option_type, flag_stop_loss, flag_time_limit_s, flag_slippage_ticks,
          flag_tick_size, flag_place_path, flag_cancel_path}) {
        check(refused_with(without(manual_args(), flag), DrillArgError::INCOMPLETE, flag),
              "args: missing " + std::string{flag} + " refused");
    }
    check(refused_with(replaced(manual_args(), "--option-type", "--option-type=STRADDLE"),
                       DrillArgError::INVALID_VALUE, flag_option_type),
          "args: bad option type refused");
    check(refused_with(replaced(manual_args(), "--stop-loss", "--stop-loss=1.234"),
                       DrillArgError::INVALID_VALUE, flag_stop_loss),
          "args: bad stop refused");
    check(
        refused_with(replaced(manual_args(), "--feed-uri", "--feed-uri=https://feed.example.net/"),
                     DrillArgError::INVALID_VALUE, flag_feed_uri),
        "args: non-wss feed refused");
    check(refused_with(replaced(manual_args(), "--xts-instrument-id", "--xts-instrument-id=0"),
                       DrillArgError::INVALID_VALUE, flag_xts_instrument_id),
          "args: zero id refused");
    {
        std::vector<std::string> a = manual_args();
        a.push_back("--LT_DHAN_FEED_URI=wss://feed.example.net/");
        check(refused_with(a, DrillArgError::UNKNOWN_ARGUMENT), "args: feed URI key refused");
        std::vector<std::string> b = manual_args();
        b.push_back("--stop-loss=5");
        check(refused_with(b, DrillArgError::DUPLICATE, flag_stop_loss), "args: duplicate refused");
    }
    // Guard.
    {
        const auto r = parse(without(manual_args(), "--execute-strategy"));
        const auto* o = std::get_if<StrategyOptions>(&r);
        check(o != nullptr && check_strategy_guard(*o) == DrillGuardRefusal::EXECUTE_FLAG_MISSING,
              "guard: execute flag");
        const auto r2 = parse(without(manual_args(), "--auth-id"));
        const auto* o2 = std::get_if<StrategyOptions>(&r2);
        check(o2 != nullptr && check_strategy_guard(*o2) == DrillGuardRefusal::AUTH_ID_MISSING,
              "guard: auth id");
        const auto r3 = parse(manual_args());
        check(!check_strategy_guard(std::get<StrategyOptions>(r3)), "guard: passes");
    }
}

// ---------------------------------------------------------------------------
// Vocabulary, packets, latch
// ---------------------------------------------------------------------------

bool vocabulary_refused(const MapConfigSource& source, ConfigErrorKind kind, std::string_view key)
{
    const auto r = load_strategy_vocabulary(source);
    const auto* e = std::get_if<ConfigError>(&r);
    return e != nullptr && e->kind == kind && e->key == key;
}

void test_vocabulary()
{
    const StrategyVocabulary v = vocabulary();
    check(v.order.side_buy_value == "SYN_BUY" && v.side_sell_value == "SYN_SELL" &&
              v.feed_segment == 2 && v.feed_timeout == milliseconds{2000} &&
              v.order.tag_prefix == "SG",
          "vocabulary: loaded from LT_STRATEGY_ keys");
    {
        // The canary's keys are never read, and a refusal names the strategy key.
        MapConfigSource canary_only;
        canary_only.set("LT_CANARY_PLACE_INSTRUMENT_FIELD", "ins");
        check(vocabulary_refused(canary_only, ConfigErrorKind::MISSING,
                                 "LT_STRATEGY_PLACE_INSTRUMENT_FIELD"),
              "vocabulary: LT_CANARY_ keys ignored; refusal names the LT_STRATEGY_ key");
    }
    {
        MapConfigSource source;
        set_strategy_vocabulary(source);
        source.set(std::string{key_strategy_place_side_sell_value}, "SYN_BUY");
        check(vocabulary_refused(source, ConfigErrorKind::INVALID_VALUE,
                                 key_strategy_place_side_sell_value),
              "vocabulary: sell value equal to buy refused");
    }
    {
        MapConfigSource source;
        set_strategy_vocabulary(source);
        source.set(std::string{key_strategy_feed_segment}, "256");
        check(vocabulary_refused(source, ConfigErrorKind::OUT_OF_RANGE, key_strategy_feed_segment),
              "vocabulary: segment 256 refused");
    }
    {
        MapConfigSource source;
        set_strategy_vocabulary(source);
        source.set(std::string{key_strategy_feed_timeout_ms}, "999");
        check(
            vocabulary_refused(source, ConfigErrorKind::OUT_OF_RANGE, key_strategy_feed_timeout_ms),
            "vocabulary: feed timeout 999 ms refused");
        source.set(std::string{key_strategy_feed_timeout_ms}, "30001");
        check(
            vocabulary_refused(source, ConfigErrorKind::OUT_OF_RANGE, key_strategy_feed_timeout_ms),
            "vocabulary: feed timeout 30001 ms refused");
    }
    {
        MapConfigSource source;
        set_strategy_vocabulary(source);
        source.set("LT_STRATEGY_POLL_INTERVAL_MS", "999");
        check(vocabulary_refused(source, ConfigErrorKind::OUT_OF_RANGE,
                                 "LT_STRATEGY_POLL_INTERVAL_MS"),
              "vocabulary: canary limits apply under the strategy prefix");
    }
}

void test_packets()
{
    StrategyQuote q;
    check(read_strategy_packet(full_packet(12345, 12350), segment, security, q) ==
                  StrategyPacket::QUOTE &&
              q == StrategyQuote{12345, 12350},
          "packet: Full packet read to paise");
    q = {};
    check(read_strategy_packet(full_packet(12345, 12350, 1), segment, security, q) ==
                  StrategyPacket::OTHER &&
              q == StrategyQuote{},
          "packet: other segment ignored");
    check(read_strategy_packet(full_packet(12345, 12350, segment, 777), segment, security, q) ==
              StrategyPacket::OTHER,
          "packet: other security ignored");
    check(read_strategy_packet(full_packet(12345, 12350, segment, security, 161, 162), segment,
                               security, q) == StrategyPacket::MALFORMED,
          "packet: short Full packet malformed");
    check(read_strategy_packet(full_packet(12345, 12350, segment, security, 162, 50), segment,
                               security, q) == StrategyPacket::MALFORMED,
          "packet: wrong length field malformed");
    check(read_strategy_packet(full_packet(12350, 12345), segment, security, q) ==
              StrategyPacket::MALFORMED,
          "packet: crossed book malformed");
    {
        std::vector<std::uint8_t> nan = full_packet(12345, 12350);
        put_u32(nan, 62 + 16, 0x7FC00000U);
        check(read_strategy_packet(nan, segment, security, q) == StrategyPacket::MALFORMED,
              "packet: NaN ask malformed");
        std::vector<std::uint8_t> zero = full_packet(12345, 12350);
        put_u32(zero, 62 + 12, 0U);
        check(read_strategy_packet(zero, segment, security, q) == StrategyPacket::MALFORMED,
              "packet: zero bid malformed");
    }
    {
        std::vector<std::uint8_t> disconnect(10, 0);
        disconnect[0] = 50;
        check(read_strategy_packet(disconnect, segment, security, q) == StrategyPacket::DISCONNECT,
              "packet: venue Disconnect");
        std::vector<std::uint8_t> ticker = full_packet(12345, 12350);
        ticker[0] = 2;
        check(read_strategy_packet(ticker, segment, security, q) == StrategyPacket::OTHER,
              "packet: Ticker code ignored");
        check(read_strategy_packet(std::vector<std::uint8_t>(4, 8), segment, security, q) ==
                  StrategyPacket::OTHER,
              "packet: shorter than a header ignored");
    }
}

void test_latch()
{
    StrategyLatch latch;
    check(!latch.claim_exit(), "latch: no exit before the entry");
    check(latch.claim_entry() && !latch.claim_entry(), "latch: entry once");
    latch.trip(StrategyTripCause::FEED_LOST);
    latch.trip(StrategyTripCause::EXIT_NOT_FILLED);
    check(latch.cause() == StrategyTripCause::FEED_LOST, "latch: first cause kept");
    check(latch.claim_exit() && !latch.claim_exit(), "latch: exit once, even when tripped");

    StrategyLatch tripped;
    tripped.trip(StrategyTripCause::UNEXPECTED_STATE);
    check(!tripped.claim_entry(), "latch: no entry once tripped");
}

// ---------------------------------------------------------------------------
// Sequence
// ---------------------------------------------------------------------------

void test_pass_on_time_limit()
{
    Run run;
    const StrategyReport r = run.go(plan(60));
    check(r.outcome == StrategyOutcome::PASS && !r.trip, "time: PASS, latch armed");
    for (std::size_t i = 0; i < strategy_step_count; ++i) {
        const auto s = static_cast<StrategyStep>(i);
        const bool cancel_step =
            s == StrategyStep::ENTRY_CANCEL || s == StrategyStep::ENTRY_CANCEL_CONFIRM;
        check(r.steps[i].result ==
                      (cancel_step ? DrillStepResult::SKIPPED : DrillStepResult::PASS) &&
                  (!cancel_step || !r.steps[i].error),
              "time: step " + std::string{to_string(s)});
    }
    check(step(r, StrategyStep::HOLD).exit_reason == StrategyExitReason::TIME_LIMIT,
          "time: exit reason");
    check(run.feed.opened_with ==
              DhanFeedSubscription{DhanFeedMode::FULL, {DhanFeedInstrument{segment, security}}},
          "time: feed subscribed to the option, FULL");
    check(run.feed.closes == 1, "time: feed closed");

    const HttpRequest* entry = run.rest.nth(strategy_operation_place, 0);
    const HttpRequest* exit = run.rest.nth(strategy_operation_place, 1);
    check(entry != nullptr &&
              entry->body == R"({"ins":9002,"sd":"SYN_SELL","q":65,"px":100.00,"tg":"SG98765",)"
                             R"("seg":"SEGA","prd":"PRDA"})",
          "time: entry SELL 65 at the best bid");
    // Ask 100.10 + 20 ticks of 0.05 = 101.10.
    check(exit != nullptr && exit->body ==
                                 R"({"ins":9002,"sd":"SYN_BUY","q":65,"px":101.10,"tg":"SG98766",)"
                                 R"("seg":"SEGA","prd":"PRDA"})",
          "time: exit BUY 65 at ask + 20 ticks");
    check(step(r, StrategyStep::ENTRY_PLACE).limit_paise == 10000U &&
              step(r, StrategyStep::EXIT_PLACE).limit_paise == 10110U,
          "time: limits reported in paise");
    check(run.rest.count(strategy_operation_cancel) == 0, "time: nothing cancelled");
    const HttpRequest* session = run.rest.nth(strategy_operation_session, 0);
    check(session != nullptr && contains(session->body, cred_a) && contains(session->body, cred_b),
          "time: session body carries the credentials");
}

// Ratified choice 4: the clock starts at the entry submission, not the fill.
void test_time_from_submission()
{
    Run run;
    const StrategyReport r = run.go(plan(10));
    check(r.outcome == StrategyOutcome::PASS, "submission: PASS");
    const milliseconds held = *step(r, StrategyStep::HOLD).latency;
    const milliseconds confirm = *step(r, StrategyStep::ENTRY_CONFIRM).latency;
    const milliseconds place = *step(r, StrategyStep::ENTRY_PLACE).latency;
    const milliseconds total = place + confirm + held;
    check(total >= milliseconds{10000} && total < milliseconds{10100},
          "submission: place + confirm + hold = the time limit");
    check(confirm > milliseconds{900}, "submission: the fill took time out of the limit");
}

void test_stop_loss()
{
    Run run;
    // Entry at 100.00; stop 10.00 points: an ask of 110.00 stops, 109.95 does not.
    run.feed.changes.push_back({milliseconds{4000}, StrategyQuote{10950, 10995}});
    run.feed.changes.push_back({milliseconds{6000}, StrategyQuote{10990, 11000}});
    const StrategyReport r = run.go(plan(60));
    check(r.outcome == StrategyOutcome::PASS, "stop: PASS");
    check(step(r, StrategyStep::HOLD).exit_reason == StrategyExitReason::STOP_LOSS, "stop: reason");
    const milliseconds held = *step(r, StrategyStep::HOLD).latency;
    check(held > milliseconds{4000} && held < milliseconds{6000}, "stop: at the 110.00 ask");
    // Ask 110.00 + 20 ticks = 111.00.
    check(step(r, StrategyStep::EXIT_PLACE).limit_paise == 11100U, "stop: exit at ask + buffer");
}

void test_entry_not_filled()
{
    Run run;
    run.rest.book = [](const FakeRest& rest) {
        const bool cancelled = rest.count(strategy_operation_cancel) > 0;
        return ok(book_of({book_entry(entry_tag, "7001", cancelled ? "S_CXL" : "S_OPEN", 0)}));
    };
    const StrategyReport r = run.go();
    check(r.outcome == StrategyOutcome::FAIL && !r.trip, "unfilled: FAIL, latch armed");
    check(step_is(r, StrategyStep::ENTRY_CONFIRM, DrillStepResult::FAIL,
                  StrategyError::STATE_TIMEOUT),
          "unfilled: confirm timed out");
    const milliseconds window = *step(r, StrategyStep::ENTRY_CONFIRM).latency;
    check(window >= strategy_fill_window && window < strategy_fill_window + milliseconds{1100},
          "unfilled: 5 s window");
    check(step_is(r, StrategyStep::ENTRY_CANCEL, DrillStepResult::PASS) &&
              step_is(r, StrategyStep::ENTRY_CANCEL_CONFIRM, DrillStepResult::PASS),
          "unfilled: cancelled and confirmed");
    const HttpRequest* cancel = run.rest.nth(strategy_operation_cancel, 0);
    check(cancel != nullptr && cancel->method == HttpMethod::DELETE_ &&
              cancel->target == std::string{base_uri} + "/s/pull?oid=7001",
          "unfilled: cancel names the order");
    check(run.rest.count(strategy_operation_place) == 1, "unfilled: no exit order");
    check(step_is(r, StrategyStep::HOLD, DrillStepResult::SKIPPED,
                  StrategyError::PREREQUISITE_FAILED),
          "unfilled: hold skipped");
}

void test_partial_entry()
{
    Run run;
    run.rest.book = [](const FakeRest& rest) {
        std::vector<std::string> entries;
        const bool cancelled = rest.count(strategy_operation_cancel) > 0;
        entries.push_back(book_entry(entry_tag, "7001", cancelled ? "S_CXL" : "S_OPEN", 30));
        if (rest.count(strategy_operation_place) >= 2) {
            entries.push_back(book_entry(exit_tag, "7002", "S_FILL", 30));
        }
        return ok(book_of(entries));
    };
    const StrategyReport r = run.go();
    check(r.outcome == StrategyOutcome::MANUAL_ACTION_REQUIRED &&
              r.trip == StrategyTripCause::PARTIAL_FILL,
          "partial: MANUAL_ACTION_REQUIRED, PARTIAL_FILL");
    check(
        step_is(r, StrategyStep::ENTRY_CONFIRM, DrillStepResult::FAIL, StrategyError::PARTIAL_FILL),
        "partial: confirm reports the partial fill");
    check(run.rest.count(strategy_operation_cancel) == 1, "partial: remainder cancelled");
    check(step(r, StrategyStep::HOLD).exit_reason == StrategyExitReason::ENTRY_INCOMPLETE &&
              step(r, StrategyStep::HOLD).result == DrillStepResult::SKIPPED,
          "partial: no hold");
    const HttpRequest* exit = run.rest.nth(strategy_operation_place, 1);
    check(exit != nullptr && contains(exit->body, R"("sd":"SYN_BUY","q":30,)"),
          "partial: filled 30 squared off with a BUY of 30");
    check(step_is(r, StrategyStep::EXIT_CONFIRM, DrillStepResult::PASS),
          "partial: square-off filled");
}

void test_exit_not_filled()
{
    Run run;
    run.rest.book = [](const FakeRest& rest) {
        std::vector<std::string> entries;
        entries.push_back(book_entry(entry_tag, "7001", "S_FILL", 65));
        if (rest.count(strategy_operation_place) >= 2) {
            entries.push_back(book_entry(exit_tag, "7002", "S_OPEN", 0));
        }
        return ok(book_of(entries));
    };
    const StrategyReport r = run.go(plan(5));
    check(r.outcome == StrategyOutcome::MANUAL_ACTION_REQUIRED &&
              r.trip == StrategyTripCause::EXIT_NOT_FILLED,
          "exit unfilled: MANUAL_ACTION_REQUIRED, EXIT_NOT_FILLED");
    const milliseconds window = *step(r, StrategyStep::EXIT_CONFIRM).latency;
    check(window >= strategy_fill_window && window < strategy_fill_window + milliseconds{1100},
          "exit unfilled: 5 s window");
    check(run.rest.count(strategy_operation_cancel) == 0 &&
              run.rest.count(strategy_operation_place) == 2,
          "exit unfilled: the exit is left working (no cancel, no second exit)");
}

void test_feed_lost_in_hold()
{
    Run run;
    run.feed.disconnect_at = milliseconds{8000};
    const StrategyReport r = run.go(plan(60));
    check(r.outcome == StrategyOutcome::MANUAL_ACTION_REQUIRED &&
              r.trip == StrategyTripCause::FEED_LOST,
          "feed lost: MANUAL_ACTION_REQUIRED, FEED_LOST");
    check(step_is(r, StrategyStep::HOLD, DrillStepResult::FAIL, StrategyError::FEED_LOST) &&
              step(r, StrategyStep::HOLD).exit_reason == StrategyExitReason::FEED_LOST,
          "feed lost: hold reports it");
    check(step_is(r, StrategyStep::EXIT_PLACE, DrillStepResult::PASS) &&
              step_is(r, StrategyStep::EXIT_CONFIRM, DrillStepResult::PASS),
          "feed lost: still squared off at the last ask");
}

void test_feed_stale_in_hold()
{
    Run run;
    run.feed.silence_at = milliseconds{8000};
    const StrategyReport r = run.go(plan(60));
    check(r.outcome == StrategyOutcome::MANUAL_ACTION_REQUIRED &&
              r.trip == StrategyTripCause::FEED_STALE,
          "feed stale: MANUAL_ACTION_REQUIRED, FEED_STALE");
    check(step(r, StrategyStep::HOLD).exit_reason == StrategyExitReason::FEED_STALE,
          "feed stale: hold reports it");
}

void test_feed_never_ready()
{
    {
        Run run;
        run.feed.connect = false;
        const StrategyReport r = run.go();
        check(r.outcome == StrategyOutcome::FAIL &&
                  step_is(r, StrategyStep::FEED, DrillStepResult::FAIL,
                          StrategyError::FEED_NOT_CONNECTED),
              "feed: never connected, FAIL");
        check(run.rest.requests.empty(), "feed: no REST request without a feed");
    }
    {
        Run run;
        run.feed.silence_at = milliseconds{0};
        const StrategyReport r = run.go();
        check(step_is(r, StrategyStep::FEED, DrillStepResult::FAIL, StrategyError::FEED_NO_QUOTE) &&
                  run.rest.requests.empty(),
              "feed: no quote, FAIL before any request");
    }
    {
        Run run;
        run.feed.open_status = DhanFeedOpenStatus::NOT_STARTED;
        const StrategyReport r = run.go();
        check(
            step_is(r, StrategyStep::FEED, DrillStepResult::FAIL, StrategyError::FEED_NOT_STARTED),
            "feed: not started, FAIL");
    }
}

void test_placement_failures()
{
    {
        Run run;
        run.rest.answers[std::string{strategy_operation_place}].clear();
        run.rest.fail(strategy_operation_place, TransportFailure::NOT_SENT);
        const StrategyReport r = run.go();
        check(r.outcome == StrategyOutcome::FAIL && run.rest.count(strategy_operation_book) == 0,
              "place not sent: FAIL, no book read");
    }
    {
        Run run;
        run.rest.answers[std::string{strategy_operation_place}].clear();
        run.rest.fail(strategy_operation_place, TransportFailure::OUTCOME_UNKNOWN);
        run.rest.book = [](const FakeRest&) { return ok(book_of({})); };
        const StrategyReport r = run.go();
        check(r.outcome == StrategyOutcome::MANUAL_ACTION_REQUIRED &&
                  r.trip == StrategyTripCause::PLACEMENT_UNCERTAIN,
              "place unknown, never seen: MANUAL_ACTION_REQUIRED");
    }
    {
        Run run;
        run.rest.answers[std::string{strategy_operation_place}].clear();
        run.rest.respond(strategy_operation_place, 400, R"({"error":"x"})");
        run.rest.book = [](const FakeRest&) { return ok(book_of({})); };
        const StrategyReport r = run.go();
        check(r.outcome == StrategyOutcome::FAIL && !r.trip,
              "place refused (4xx), never seen: FAIL");
    }
    {
        Run run;
        run.rest.book = [](const FakeRest&) {
            return ok(book_of({book_entry(entry_tag, "7001", "S_REJ", 0)}));
        };
        const StrategyReport r = run.go();
        check(r.outcome == StrategyOutcome::FAIL &&
                  step_is(r, StrategyStep::ENTRY_CONFIRM, DrillStepResult::FAIL,
                          StrategyError::ORDER_REJECTED),
              "entry rejected: FAIL");
    }
    {
        Run run;
        run.rest.book = [](const FakeRest&) {
            return ok(book_of({book_entry(entry_tag, "7001", "S_OPEN", 0),
                               book_entry(entry_tag, "7003", "S_OPEN", 0)}));
        };
        const StrategyReport r = run.go();
        check(r.outcome == StrategyOutcome::MANUAL_ACTION_REQUIRED &&
                  r.trip == StrategyTripCause::ORDER_AMBIGUOUS,
              "entry ambiguous: MANUAL_ACTION_REQUIRED");
    }
    {
        Run run;
        run.feed.quote = StrategyQuote{10002, 10010};  // Bid off the 0.05 tick.
        const StrategyReport r = run.go();
        check(r.outcome == StrategyOutcome::FAIL &&
                  step_is(r, StrategyStep::ENTRY_PLACE, DrillStepResult::FAIL,
                          StrategyError::PRICE_INVALID) &&
                  run.rest.count(strategy_operation_place) == 0,
              "bid off the tick: nothing placed");
    }
    {
        Run run;
        StrategyPlan p = plan();
        p.instrument.lot_size = 50;
        const StrategyReport r = run.go(p);
        check(r.outcome == StrategyOutcome::FAIL && run.feed.opens == 0 &&
                  run.rest.requests.empty(),
              "plan outside the envelope (lot 50): nothing opened or sent");
        StrategyPlan p2 = plan();
        p2.envelope.stop_paise = 1001;
        Run run2;
        check(run2.go(p2).outcome == StrategyOutcome::FAIL && run2.rest.requests.empty(),
              "plan outside the envelope (stop): nothing sent");
    }
}

// ---------------------------------------------------------------------------
// Command-line driver
// ---------------------------------------------------------------------------

const std::string dhan_master = "ID,SYM,KIND,EXP,STRIKE,OT,LOT,TICK\n"
                                "501,UNDX,OPTX,2026-10-06,25300,C,65,0.05\n"
                                "502,UNDX,OPTX,2026-10-06,25350,C,65,0.05\n"
                                "503,UNDX,OPTX,2026-10-13,25350,C,65,0.05\n"
                                "504,UNDX,OPTX,2026-10-06,24800,P,65,0.05\n"
                                "505,OTHR,OPTX,2026-10-06,25350,C,30,0.05\n";
const std::string xts_master = "ID,SYM,KIND,EXP,STRIKE,OT,LOT,TICK\n"
                               "9001,UNDX,OPTX,2026-10-06,25300,C,65,0.05\n"
                               "9002,UNDX,OPTX,2026-10-06,25350,C,65,0.05\n"
                               "9003,UNDX,OPTX,2026-10-13,25350,C,65,0.05\n"
                               "9004,UNDX,OPTX,2026-10-06,24800,P,65,0.05\n";

class RestProxy final : public HttpTransportPort {
  public:
    explicit RestProxy(FakeRest& target) : target_{target} {}
    HttpResult send(const HttpRequest& request) noexcept override { return target_.send(request); }

  private:
    FakeRest& target_;
};

class FeedProxy final : public DhanFeedTransportPort {
  public:
    explicit FeedProxy(ScriptFeed& target) : target_{target} {}
    DhanFeedOpenStatus open(const DhanFeedSubscription& s) noexcept override
    {
        return target_.open(s);
    }
    std::optional<DhanFeedFrame> poll() noexcept override { return target_.poll(); }
    void close() noexcept override { target_.close(); }

  private:
    ScriptFeed& target_;
};

class FakeEnvironment final : public StrategyEnvironment {
  public:
    FakeEnvironment() : rest{fake_clock}, feed{fake_clock}
    {
        rest.respond(strategy_operation_session, 200, std::string{session_ok});
        rest.respond(strategy_operation_place, 200, R"({"result":{"oid":7001}})");
        rest.respond(strategy_operation_place, 200, R"({"result":{"oid":7002}})");
        rest.book = venue_fills;
        files["synthetic/dhan_master.csv"] = dhan_master;
        files["synthetic/xts_master.csv"] = xts_master;
    }

    const ConfigSource& configuration() noexcept override { return config; }

    std::variant<DrillRestCredentials, DrillCredentialFailure>
    take_rest_credentials() noexcept override
    {
        ++credential_reads;
        return rest_credentials();
    }

    std::variant<WinDhanFeedTransport::Credentials, DrillCredentialFailure>
    take_feed_credentials() noexcept override
    {
        ++credential_reads;
        if (feed_credential_failure) {
            return *feed_credential_failure;
        }
        return WinDhanFeedTransport::Credentials{std::move(*Credential::create("SYNCLID3")),
                                                 std::move(*Credential::create("SYNFTOK4"))};
    }

    std::variant<std::unique_ptr<HttpTransportPort>, StartupError>
    make_rest_transport(const RestConfig& /*config*/) noexcept override
    {
        ++transports;
        return std::unique_ptr<HttpTransportPort>{std::make_unique<RestProxy>(rest)};
    }

    std::variant<std::unique_ptr<DhanFeedTransportPort>, StartupError>
    make_feed_transport(const StreamConfig& /*config*/, DhanVocabulary /*vocabulary*/,
                        WinDhanFeedTransport::Credentials /*credentials*/) noexcept override
    {
        ++transports;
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

    std::optional<std::string> run_date() noexcept override { return date; }
    DrillClock& clock() noexcept override { return fake_clock; }
    std::uint64_t order_tag_seed() noexcept override { return tag_seed; }
    void out(std::string_view line) noexcept override { out_lines.emplace_back(line); }
    void err(std::string_view line) noexcept override { err_lines.emplace_back(line); }

    [[nodiscard]] int touches() const noexcept
    {
        return credential_reads + transports + file_reads;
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

    MapConfigSource config = full_environment();
    FakeClock fake_clock;
    FakeRest rest;
    ScriptFeed feed;
    std::map<std::string, std::string> files;
    std::optional<std::string> date{"2026-10-05"};
    std::optional<DrillCredentialFailure> feed_credential_failure;
    int credential_reads{0};
    int transports{0};
    int file_reads{0};
    std::vector<std::string> out_lines;
    std::vector<std::string> err_lines;
};

int run_cli(FakeEnvironment& env, const std::vector<std::string>& args)
{
    const std::vector<std::string_view> views = view_of(args);
    return run_strategy_cli(views, env);
}

// Nothing outside the H10 allow-list: no credential, token, auth id, tag,
// file path, URI, or path.
void check_no_secrets(const FakeEnvironment& env, std::string_view what)
{
    const std::string all = env.all_output();
    for (const std::string_view secret :
         {cred_a, cred_b, std::string_view{"TOKSYN9"}, std::string_view{"SYNCLID3"},
          std::string_view{"SYNFTOK4"}, gate_id, entry_tag, exit_tag,
          std::string_view{"synthetic/"}, std::string_view{"example"}, std::string_view{"/s/"},
          std::string_view{"oid"}, std::string_view{"ins"}}) {
        check(!contains(all, secret), std::string{what} + ": no '" + std::string{secret} + "'");
    }
}

void test_cli()
{
    {
        FakeEnvironment env;
        check(run_cli(env, manual_args()) == strategy_exit_pass, "cli manual: PASS exit 0");
        check(!env.out_lines.empty() &&
                  env.out_lines.front() ==
                      "strategy envelope=PASS lot=65 stop_paise=1000 time_limit_s=3 "
                      "slippage_ticks=20 tick_paise=5 option_type=CALL source=MANUAL",
              "cli manual: envelope line");
        check(env.out_lines.size() == 2 + strategy_step_count &&
                  env.out_lines.back() ==
                      "strategy summary=PASS steps=9 failed=0 skipped=2 latch=ARMED",
              "cli manual: one line per step and a summary");
        check_no_secrets(env, "cli manual");
        check(env.file_reads == 0, "cli manual: no master read");
    }
    {
        FakeEnvironment env;
        check(run_cli(env, master_args()) == strategy_exit_pass, "cli masters: PASS exit 0");
        check(!env.out_lines.empty() &&
                  contains(env.out_lines.front(),
                           "source=MASTERS expiry=2026-10-06 strike_paise=2535000"),
              "cli masters: nearest expiry, 1% OTM call strike");
        check(env.feed.opened_with &&
                  env.feed.opened_with->instruments ==
                      std::vector<DhanFeedInstrument>{DhanFeedInstrument{segment, 502}},
              "cli masters: feed id from the market-data master");
        const HttpRequest* entry = env.rest.nth(strategy_operation_place, 0);
        check(entry != nullptr && contains(entry->body, R"("ins":9002,)"),
              "cli masters: order id from the execution master");
        check_no_secrets(env, "cli masters");
    }
    {
        FakeEnvironment env;
        env.files["synthetic/health.json"] = R"({"current_nifty_ltp": 25080.00})";
        std::vector<std::string> args =
            replaced(master_args(), "--spot-price", "--spot-file=synthetic/health.json");
        check(run_cli(env, args) == strategy_exit_pass, "cli masters with spot-file: PASS exit 0");
        check(!env.out_lines.empty() &&
                  contains(env.out_lines.front(),
                           "source=MASTERS expiry=2026-10-06 strike_paise=2535000"),
              "cli masters with spot-file: nearest expiry, 1% OTM call strike");
        check_no_secrets(env, "cli spot-file pass");
    }
    {
        FakeEnvironment env;
        std::vector<std::string> args =
            replaced(master_args(), "--spot-price", "--spot-file=synthetic/health.json");
        check(run_cli(env, args) == strategy_exit_setup_failed &&
                  contains(env.all_output(), "file_error=NOT_FOUND file=SPOT") &&
                  !contains(env.all_output(), "synthetic/"),
              "cli: missing spot-file, setup failed, path not printed");
        check_no_secrets(env, "cli spot-file missing");
    }
    {
        FakeEnvironment env;
        env.files["synthetic/health.json"] = R"({"current_nifty_ltp": 0.0})";
        std::vector<std::string> args =
            replaced(master_args(), "--spot-price", "--spot-file=synthetic/health.json");
        check(run_cli(env, args) == strategy_exit_setup_failed &&
                  contains(env.all_output(), "spot_error=SPOT_UNAVAILABLE") &&
                  !contains(env.all_output(), "synthetic/"),
              "cli: invalid spot in health.json, setup failed, path not printed");
        check_no_secrets(env, "cli spot-file invalid");
    }
    {
        FakeEnvironment env;
        check(run_cli(env, without(manual_args(), "--execute-strategy")) == strategy_exit_refused &&
                  env.touches() == 0,
              "cli: guard refused, nothing touched");
    }
    {
        FakeEnvironment env;
        check(run_cli(env, replaced(manual_args(), "--stop-loss", "--stop-loss=10.01")) ==
                      strategy_exit_refused &&
                  env.touches() == 0 && contains(env.all_output(), "envelope=STOP_OUT_OF_RANGE"),
              "cli: stop 10.01 refused, nothing touched");
        FakeEnvironment env2;
        check(run_cli(env2, replaced(manual_args(), "--time-limit-s", "--time-limit-s=301")) ==
                      strategy_exit_refused &&
                  env2.touches() == 0,
              "cli: 301 s refused, nothing touched");
    }
    {
        FakeEnvironment env;
        env.files["synthetic/xts_master.csv"] =
            "ID,SYM,KIND,EXP,STRIKE,OT,LOT,TICK\n9002,UNDX,OPTX,2026-10-06,25350,C,75,0.05\n";
        env.files["synthetic/dhan_master.csv"] =
            "ID,SYM,KIND,EXP,STRIKE,OT,LOT,TICK\n502,UNDX,OPTX,2026-10-06,25350,C,75,0.05\n";
        check(run_cli(env, master_args()) == strategy_exit_refused &&
                  contains(env.all_output(), "envelope=LOT_SIZE_MISMATCH") &&
                  env.credential_reads == 0 && env.transports == 0,
              "cli: lot 75 in the masters refused before any credential");
    }
    {
        FakeEnvironment env;
        env.date = "2026-10-14";  // After every listed expiry.
        check(run_cli(env, master_args()) == strategy_exit_refused &&
                  contains(env.all_output(), "envelope=INSTRUMENT_NOT_FOUND"),
              "cli: no expiry on or after the run date refused");
    }
    {
        FakeEnvironment env;
        check(run_cli(env, replaced(master_args(), "--tick-size", "--tick-size=0.10")) ==
                      strategy_exit_refused &&
                  contains(env.all_output(), "envelope=TICK_MISMATCH"),
              "cli: tick differing from the master refused");
    }
    {
        FakeEnvironment env;
        env.files.erase("synthetic/xts_master.csv");
        check(run_cli(env, master_args()) == strategy_exit_setup_failed &&
                  contains(env.all_output(), "file_error=NOT_FOUND master=XTS") &&
                  !contains(env.all_output(), "synthetic/"),
              "cli: missing master, setup failed, path not printed");
    }
    {
        FakeEnvironment env;
        env.config.set(std::string{key_strategy_feed_segment}, "9");  // Not in LT_DHAN_SEGMENTS.
        check(run_cli(env, manual_args()) == strategy_exit_setup_failed &&
                  contains(env.all_output(), "key=LT_STRATEGY_FEED_SEGMENT") &&
                  env.credential_reads == 0,
              "cli: segment unknown to the feed vocabulary refused before any credential");
    }
    {
        FakeEnvironment env;
        env.feed_credential_failure =
            DrillCredentialFailure{DrillCredentialError::MISSING, "STRATEGY_FEED_TOKEN"};
        check(run_cli(env, manual_args()) == strategy_exit_setup_failed && env.transports == 0,
              "cli: feed credential missing, no transport");
    }
    {
        FakeEnvironment env;
        env.rest.book = [](const FakeRest& rest) {
            std::vector<std::string> entries{book_entry(entry_tag, "7001", "S_FILL", 65)};
            if (rest.count(strategy_operation_place) >= 2) {
                entries.push_back(book_entry(exit_tag, "7002", "S_OPEN", 0));
            }
            return ok(book_of(entries));
        };
        check(run_cli(env, manual_args()) == strategy_exit_manual_action &&
                  contains(env.all_output(), "MANUAL_ACTION_REQUIRED: square off"),
              "cli: exit unfilled, exit 4 with the operator notice");
        check_no_secrets(env, "cli manual action");
    }
}

}  // namespace

int main()
{
    test_envelope();
    test_arguments();
    test_parse_spot_json();
    test_vocabulary();
    test_packets();
    test_latch();
    test_pass_on_time_limit();
    test_time_from_submission();
    test_stop_loss();
    test_entry_not_filled();
    test_partial_entry();
    test_exit_not_filled();
    test_feed_lost_in_hold();
    test_feed_stale_in_hold();
    test_feed_never_ready();
    test_placement_failures();
    test_cli();
    return lt_test::finish("test_strategy_drill");
}
