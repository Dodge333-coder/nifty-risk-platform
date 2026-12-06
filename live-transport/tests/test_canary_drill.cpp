// The 1-lot options canary drill at its offline boundaries (LIVE-TR-004;
// TPLAT-065 section 2; ADR-0005 H4-H10):
// - price parsing and the binding envelope, at and just past each limit;
// - command-line parsing, the guard, and the injected order vocabulary;
// - the strict order book and placement-response reads;
// - the place-query-cancel sequence against an in-memory REST port on a fake
//   clock: PASS, every FAIL path that leaves no working order, and every
//   path that ends in MANUAL_ACTION_REQUIRED (uncertain placement, fill,
//   cancel failure, timeouts, ambiguity);
// - the fail-closed latch;
// - the command-line driver: a refused guard or envelope reads no credential
//   and creates no transport, the credential variables are scrubbed, and
//   nothing outside the H10 allow-list is printed.
// No socket is opened and no request reaches a network stack. Hosts are RFC
// 2606 reserved names; every credential, field name, status, and value is
// synthetic, none is the venue's.

#include "test_support.hpp"

#include <live_transport/canary_drill.hpp>

#include <cstdlib>
#include <deque>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace live_transport {

// Read access to a Credential's value, for these tests only.
struct CredentialTestPeer {
    static std::string_view view(const Credential& c) { return CredentialAccess::view(c); }
};

}  // namespace live_transport

using namespace live_transport;
using namespace trading_platform::adapters;
using lt_test::check;
using std::chrono::milliseconds;

namespace {

// Synthetic values. None is a real credential, name, or endpoint.
constexpr std::string_view base_uri = "https://api.example.com/v1";
constexpr std::string_view session_path = "/s/login";
constexpr std::string_view orders_path = "/s/book";
constexpr std::string_view place_path = "/s/put";
constexpr std::string_view cancel_path = "/s/pull";
constexpr std::string_view gate_id = "GATE-SYNTH-65";
constexpr std::string_view cred_a = "SYNAPPK1";
constexpr std::string_view cred_b = "SYNSECR2";
constexpr std::string_view session_value = "TOKSYN9";
constexpr std::uint64_t tag_seed = 98765;
constexpr std::string_view tag = "CN98765";
constexpr std::string_view session_ok = R"({"result":{"tok":"TOKSYN9"}})";
constexpr std::string_view place_ok = R"({"result":{"oid":7001}})";

std::string book_with(std::string_view status, std::string_view filled,
                      std::string_view oid = "7001", std::string_view entry_tag = tag)
{
    return R"({"result":[{"tg":"OTHER1","oid":1,"st":"S_OPEN","fq":0},{"tg":")" +
           std::string{entry_tag} + R"(","oid":)" + std::string{oid} + R"(,"st":")" +
           std::string{status} + R"(","fq":)" + std::string{filled} + "}]}";
}

const std::string book_open = book_with("S_OPEN", "0");
const std::string book_pending = book_with("S_WAIT", "0");
const std::string book_cancelled = book_with("S_CXL", "0");
const std::string book_absent = R"({"result":[{"tg":"OTHER1","oid":1,"st":"S_OPEN","fq":0}]})";

std::vector<std::string_view> view_of(const std::vector<std::string>& args)
{
    return {args.begin(), args.end()};
}

std::vector<std::string> full_args()
{
    return {"--execute-canary",
            "--auth-id=" + std::string{gate_id},
            "--rest-base-uri=" + std::string{base_uri},
            "--session-path=" + std::string{session_path},
            "--orders-path=" + std::string{orders_path},
            "--place-path=" + std::string{place_path},
            "--cancel-path=" + std::string{cancel_path},
            "--instrument-id=4242",
            "--lot-size=50",
            "--tick-size=0.05",
            "--best-bid=20.00",
            "--limit-price=19.25"};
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

std::variant<CanaryOptions, DrillArgFailure> parse(const std::vector<std::string>& args)
{
    const std::vector<std::string_view> views = view_of(args);
    return parse_canary_arguments(views);
}

bool refused_with(const std::vector<std::string>& args, DrillArgError kind,
                  std::string_view flag = {})
{
    const auto result = parse(args);
    const auto* f = std::get_if<DrillArgFailure>(&result);
    return f != nullptr && f->kind == kind && (flag.empty() || f->flag == flag);
}

void set_session_vocabulary(MapConfigSource& source)
{
    source.set(std::string{key_drill_session_app_key_field}, "fa");
    source.set(std::string{key_drill_session_secret_field}, "fs");
    source.set(std::string{key_drill_token_path}, "result.tok");
    source.set(std::string{key_drill_auth_header}, "X-Synth-Auth");
    source.set(std::string{key_drill_orders_array_path}, "result");
}

void set_canary_vocabulary(MapConfigSource& source)
{
    source.set(std::string{key_canary_place_instrument_field}, "ins");
    source.set(std::string{key_canary_place_quantity_field}, "q");
    source.set(std::string{key_canary_place_limit_price_field}, "px");
    source.set(std::string{key_canary_place_side_field}, "sd");
    source.set(std::string{key_canary_place_side_buy_value}, "SYN_BUY");
    source.set(std::string{key_canary_place_tag_field}, "tg");
    source.set(std::string{key_canary_place_static_strings}, "seg:SEGA,prd:PRDA");
    source.set(std::string{key_canary_place_static_numbers}, "dq:0");
    source.set(std::string{key_canary_place_order_id_path}, "result.oid");
    source.set(std::string{key_canary_cancel_method}, "DELETE");
    source.set(std::string{key_canary_cancel_order_id_param}, "oid");
    source.set(std::string{key_canary_cancel_tag_param}, "tg");
    source.set(std::string{key_canary_book_tag_field}, "tg");
    source.set(std::string{key_canary_book_order_id_field}, "oid");
    source.set(std::string{key_canary_book_status_field}, "st");
    source.set(std::string{key_canary_book_filled_field}, "fq");
    source.set(std::string{key_canary_status_open}, "S_OPEN,S_NEW");
    source.set(std::string{key_canary_status_cancelled}, "S_CXL");
    source.set(std::string{key_canary_status_rejected}, "S_REJ");
    source.set(std::string{key_canary_status_filled}, "S_FILL");
    source.set(std::string{key_canary_tag_prefix}, "CN");
    source.set(std::string{key_canary_poll_interval_ms}, "1000");
    source.set(std::string{key_canary_state_timeout_ms}, "5000");
}

MapConfigSource full_environment()
{
    MapConfigSource source;
    lt_test::set_recommended_limits(source);
    set_session_vocabulary(source);
    set_canary_vocabulary(source);
    return source;
}

CanaryVocabulary vocabulary()
{
    MapConfigSource source;
    set_canary_vocabulary(source);
    return std::get<CanaryVocabulary>(load_canary_vocabulary(source));
}

DrillRestVocabulary session_vocabulary()
{
    MapConfigSource source;
    set_session_vocabulary(source);
    return std::get<DrillRestVocabulary>(load_drill_rest_vocabulary(source));
}

CanaryOrderParameters valid_order() { return CanaryOrderParameters{4242, 50, 5, 2000, 1925}; }

CanaryPlan plan()
{
    CanaryPlan p;
    p.session_target = std::string{base_uri} + std::string{session_path};
    p.orders_target = std::string{base_uri} + std::string{orders_path};
    p.place_target = std::string{base_uri} + std::string{place_path};
    p.cancel_target = std::string{base_uri} + std::string{cancel_path};
    p.session_vocabulary = session_vocabulary();
    p.vocabulary = vocabulary();
    p.order = valid_order();
    p.tag = std::string{tag};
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

// Answers by operation. The last queued book answer repeats, so a test
// states only how the book changes; any other operation with nothing queued
// gets OUTCOME_UNKNOWN.
class FakeRest final : public HttpTransportPort {
  public:
    explicit FakeRest(FakeClock& clock) : clock_{clock} {}

    HttpResult send(const HttpRequest& request) noexcept override
    {
        requests.push_back(request);
        clock_.advance(latency);
        std::deque<HttpResult>& queue = answers[request.operation];
        if (queue.empty()) {
            return TransportFailure::OUTCOME_UNKNOWN;
        }
        HttpResult r = queue.front();
        if (queue.size() > 1 || request.operation != canary_operation_book) {
            queue.pop_front();
        }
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

    [[nodiscard]] const HttpRequest* first(std::string_view operation) const
    {
        for (const HttpRequest& r : requests) {
            if (r.operation == operation) {
                return &r;
            }
        }
        return nullptr;
    }

    std::map<std::string, std::deque<HttpResult>, std::less<>> answers;
    std::vector<HttpRequest> requests;
    milliseconds latency{25};

  private:
    FakeClock& clock_;
};

// A session and placement that succeed.
void happy_start(FakeRest& rest)
{
    rest.respond(canary_operation_session, 200, std::string{session_ok});
    rest.respond(canary_operation_place, 200, std::string{place_ok});
}

struct Run {
    FakeClock clock;
    FakeRest rest{clock};
    CanaryLatch latch;

    CanaryReport go(const CanaryPlan& p = plan())
    {
        const DrillRestCredentials credentials = rest_credentials();
        return CanaryDrill::run(p, rest, credentials, clock, latch);
    }
};

bool step_is(const CanaryReport& r, CanaryStep step, DrillStepResult result,
             std::optional<CanaryError> error = std::nullopt)
{
    const auto index = static_cast<std::size_t>(step);
    if (r.steps.size() != 5 || r.steps[index].step != step || r.steps[index].result != result) {
        return false;
    }
    return !error || r.steps[index].error == error;
}

class RestProxy final : public HttpTransportPort {
  public:
    explicit RestProxy(FakeRest& target) : target_{target} {}
    HttpResult send(const HttpRequest& request) noexcept override { return target_.send(request); }

  private:
    FakeRest& target_;
};

class FakeEnvironment final : public CanaryEnvironment {
  public:
    FakeEnvironment() : rest{fake_clock} {}

    const ConfigSource& configuration() noexcept override { return config; }

    std::variant<DrillRestCredentials, DrillCredentialFailure>
    take_rest_credentials() noexcept override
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
        if (startup_failure) {
            return *startup_failure;
        }
        return std::unique_ptr<HttpTransportPort>{std::make_unique<RestProxy>(rest)};
    }

    DrillClock& clock() noexcept override { return fake_clock; }
    std::uint64_t order_tag_seed() noexcept override { return tag_seed; }

    void out(std::string_view line) noexcept override { out_lines.emplace_back(line); }
    void err(std::string_view line) noexcept override { err_lines.emplace_back(line); }

    [[nodiscard]] int touches() const noexcept { return credential_reads + transports; }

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
    std::optional<DrillCredentialFailure> credential_failure;
    std::optional<StartupError> startup_failure;
    int credential_reads{0};
    int transports{0};
    std::vector<std::string> out_lines;
    std::vector<std::string> err_lines;
};

int run_cli(FakeEnvironment& env, const std::vector<std::string>& args)
{
    const std::vector<std::string_view> views = view_of(args);
    return run_canary_cli(views, env);
}

bool contains(std::string_view haystack, std::string_view needle)
{
    return haystack.find(needle) != std::string_view::npos;
}

// ---------------------------------------------------------------------------
// Prices and envelope
// ---------------------------------------------------------------------------

void test_prices()
{
    check(parse_price_paise("12.35") == 1235U, "12.35 -> 1235 paise");
    check(parse_price_paise("12.3") == 1230U, "12.3 -> 1230 paise");
    check(parse_price_paise("12") == 1200U, "12 -> 1200 paise");
    check(parse_price_paise("0.05") == 5U, "0.05 -> 5 paise");
    check(parse_price_paise("99999.99") == 9999999U, "largest price");
    for (const std::string_view bad : {"", "0", "0.00", "1.234", "-1", "+1", "1.", ".5", "123456",
                                       "1e2", " 1", "1 ", "1,5", "0x10"}) {
        check(!parse_price_paise(bad), "price refused: '" + std::string{bad} + "'");
    }
    check(format_paise(1925) == "19.25" && format_paise(5) == "0.05" && format_paise(100) == "1.00",
          "format_paise");
}

bool refused(CanaryOrderParameters p, CanaryEnvelopeRefusal why)
{
    const auto r = check_canary_envelope(p);
    const auto* e = std::get_if<CanaryEnvelopeRefusal>(&r);
    return e != nullptr && *e == why;
}

void test_envelope()
{
    const auto ok = check_canary_envelope(valid_order());
    const auto* e = std::get_if<CanaryEnvelope>(&ok);
    check(e != nullptr && e->premium_paise == 96250 && e->distance_ticks == 15 &&
              e->distance_paise == 75,
          "valid order: 15 ticks, Rs 0.75, premium Rs 962.50");

    CanaryOrderParameters p = valid_order();
    p.limit_paise = 1930;  // 14 ticks below
    check(refused(p, CanaryEnvelopeRefusal::DISTANCE_BELOW_MIN_TICKS), "14 ticks refused");
    p.limit_paise = 2000;
    check(refused(p, CanaryEnvelopeRefusal::DISTANCE_BELOW_MIN_TICKS), "limit at the bid refused");
    p.limit_paise = 2100;
    check(refused(p, CanaryEnvelopeRefusal::DISTANCE_BELOW_MIN_TICKS),
          "limit above the bid refused");
    p.limit_paise = 1926;
    check(refused(p, CanaryEnvelopeRefusal::LIMIT_NOT_ON_TICK), "limit off the tick refused");

    // A one-paisa tick: 20 ticks but only Rs 0.20 below.
    p = CanaryOrderParameters{4242, 50, 1, 2000, 1980};
    check(refused(p, CanaryEnvelopeRefusal::DISTANCE_BELOW_MIN_PAISE),
          "fewer than 75 paise refused");
    p.limit_paise = 1925;
    check(std::holds_alternative<CanaryEnvelope>(check_canary_envelope(p)),
          "exactly 75 paise accepted");

    // Premium cap: exactly Rs 5,000 passes, one tick more fails.
    p = CanaryOrderParameters{4242, 500, 5, 2000, 1000};
    check(std::holds_alternative<CanaryEnvelope>(check_canary_envelope(p)),
          "premium exactly at the cap");
    p.limit_paise = 1005;
    check(refused(p, CanaryEnvelopeRefusal::PREMIUM_ABOVE_CAP), "premium above the cap refused");

    p = valid_order();
    p.lot_size = 0;
    check(refused(p, CanaryEnvelopeRefusal::LOT_SIZE_INVALID), "lot size 0 refused");
    p.lot_size = canary_max_lot_size + 1;
    check(refused(p, CanaryEnvelopeRefusal::LOT_SIZE_INVALID), "lot size above the bound refused");
    p = valid_order();
    p.tick_paise = 0;
    check(refused(p, CanaryEnvelopeRefusal::TICK_INVALID), "tick 0 refused");
    p = valid_order();
    p.best_bid_paise = 0;
    check(refused(p, CanaryEnvelopeRefusal::PRICE_INVALID), "best bid 0 refused");
    p = valid_order();
    p.instrument_id = 0;
    check(refused(p, CanaryEnvelopeRefusal::INSTRUMENT_INVALID), "instrument 0 refused");
    p.instrument_id = canary_max_instrument_id + 1;
    check(refused(p, CanaryEnvelopeRefusal::INSTRUMENT_INVALID),
          "instrument above the bound refused");
}

// ---------------------------------------------------------------------------
// Command line, guard, vocabulary
// ---------------------------------------------------------------------------

void test_arguments()
{
    const auto result = parse(full_args());
    const auto* o = std::get_if<CanaryOptions>(&result);
    check(o != nullptr, "full command line accepted");
    if (o != nullptr) {
        const std::optional<CanaryOrderParameters> order = o->order();
        check(o->execute && o->auth_id == gate_id && order && order->instrument_id == 4242 &&
                  order->lot_size == 50 && order->tick_paise == 5 &&
                  order->best_bid_paise == 2000 && order->limit_paise == 1925,
              "values parsed");
        check(o->config.get(key_rest_base_uri) == std::string{base_uri},
              "base URI passed to the config");
    }

    for (const std::string_view flag :
         {flag_rest_base_uri, flag_session_path, flag_orders_path, flag_place_path,
          flag_cancel_path, flag_instrument_id, flag_lot_size, flag_tick_size, flag_best_bid,
          flag_limit_price}) {
        check(refused_with(without(full_args(), flag), DrillArgError::INCOMPLETE, flag),
              "missing flag refused: " + std::string{flag});
    }
    std::vector<std::string> dup = full_args();
    dup.push_back("--lot-size=50");
    check(refused_with(dup, DrillArgError::DUPLICATE, flag_lot_size), "duplicate flag refused");
    dup = full_args();
    dup.push_back("--execute-canary");
    check(refused_with(dup, DrillArgError::DUPLICATE, flag_execute_canary),
          "duplicate guard flag refused");
    check(refused_with(replaced(full_args(), "--execute-canary", "--execute-canary=yes"),
                       DrillArgError::MALFORMED, flag_execute_canary),
          "value on the guard flag refused");
    check(refused_with(replaced(full_args(), "--limit-price", "--limit-price=19.255"),
                       DrillArgError::INVALID_VALUE, flag_limit_price),
          "three decimals refused");
    check(refused_with(replaced(full_args(), "--lot-size", "--lot-size=0"),
                       DrillArgError::INVALID_VALUE, flag_lot_size),
          "lot size 0 refused");
    check(refused_with(replaced(full_args(), "--cancel-path", "--cancel-path=/s/pull?x=1"),
                       DrillArgError::INVALID_VALUE, flag_cancel_path),
          "query in a path refused");
    check(refused_with(
              replaced(full_args(), "--rest-base-uri", "--rest-base-uri=http://api.example.com/v1"),
              DrillArgError::INVALID_VALUE, flag_rest_base_uri),
          "plain http refused");
    std::vector<std::string> extra = full_args();
    extra.push_back("--side=SELL");
    check(refused_with(extra, DrillArgError::UNKNOWN_ARGUMENT), "no side flag exists");
    extra = full_args();
    extra.push_back("--quantity=2");
    check(refused_with(extra, DrillArgError::UNKNOWN_ARGUMENT), "no quantity flag exists");
    extra = full_args();
    extra.push_back("--LT_REST_BASE_URI=https://api.example.com/v1");
    check(refused_with(extra, DrillArgError::UNKNOWN_ARGUMENT), "base URI only through its flag");
}

void test_guard()
{
    auto with_guard = [](std::vector<std::string> args) {
        return std::get<CanaryOptions>(parse(args));
    };
    check(!check_canary_guard(with_guard(full_args())), "guard passes with both");
    check(check_canary_guard(with_guard(without(full_args(), "--execute-canary"))) ==
              DrillGuardRefusal::EXECUTE_FLAG_MISSING,
          "guard refuses without --execute-canary");
    check(check_canary_guard(with_guard(without(full_args(), "--auth-id"))) ==
              DrillGuardRefusal::AUTH_ID_MISSING,
          "guard refuses without --auth-id");
}

bool vocabulary_refused(std::string_view key, std::string value, ConfigErrorKind kind,
                        std::string_view named)
{
    MapConfigSource source;
    set_canary_vocabulary(source);
    if (!value.empty()) {
        source.set(std::string{key}, std::move(value));
    }
    const auto loaded = load_canary_vocabulary(source);
    const auto* e = std::get_if<ConfigError>(&loaded);
    return e != nullptr && e->kind == kind && e->key == named;
}

void test_vocabulary()
{
    const CanaryVocabulary v = vocabulary();
    check(v.side_buy_value == "SYN_BUY" && v.static_strings.size() == 2 &&
              v.static_numbers.size() == 1 && v.cancel_method == HttpMethod::DELETE_ &&
              v.cancel_tag_param == "tg" && v.status_open.size() == 2 &&
              v.poll_interval == milliseconds{1000} && v.state_timeout == milliseconds{5000},
          "vocabulary loaded");

    for (const std::string_view key :
         {key_canary_place_instrument_field, key_canary_place_side_field,
          key_canary_place_side_buy_value, key_canary_place_order_id_path, key_canary_cancel_method,
          key_canary_book_status_field, key_canary_status_cancelled, key_canary_tag_prefix,
          key_canary_poll_interval_ms}) {
        MapConfigSource source;
        set_canary_vocabulary(source);
        source.set(std::string{key}, "");
        const auto loaded = load_canary_vocabulary(source);
        const auto* e = std::get_if<ConfigError>(&loaded);
        check(e != nullptr && e->kind == ConfigErrorKind::MISSING && e->key == key,
              "empty key refused: " + std::string{key});
    }
    check(vocabulary_refused(key_canary_place_quantity_field, "ins", ConfigErrorKind::INVALID_VALUE,
                             key_canary_place_quantity_field),
          "two placement members with one name refused");
    check(vocabulary_refused(key_canary_place_static_strings, "sd:SELLX",
                             ConfigErrorKind::INVALID_VALUE, key_canary_place_static_strings),
          "a static member cannot override the side");
    check(vocabulary_refused(key_canary_place_static_numbers, "q:2", ConfigErrorKind::INVALID_VALUE,
                             key_canary_place_static_numbers),
          "a static member cannot override the quantity");
    check(vocabulary_refused(key_canary_place_static_numbers, "dq:-1",
                             ConfigErrorKind::INVALID_VALUE, key_canary_place_static_numbers),
          "a static number must be digits");
    check(vocabulary_refused(key_canary_status_rejected, "S_CXL", ConfigErrorKind::INVALID_VALUE,
                             key_canary_status_rejected),
          "overlapping status lists refused");
    check(vocabulary_refused(key_canary_status_open, "S_OPEN,S_OPEN",
                             ConfigErrorKind::INVALID_VALUE, key_canary_status_open),
          "repeated status refused");
    check(vocabulary_refused(key_canary_cancel_method, "GET", ConfigErrorKind::INVALID_VALUE,
                             key_canary_cancel_method),
          "cancel method GET refused");
    check(vocabulary_refused(key_canary_cancel_tag_param, "oid", ConfigErrorKind::INVALID_VALUE,
                             key_canary_cancel_tag_param),
          "cancel parameters must differ");
    check(vocabulary_refused(key_canary_book_filled_field, "st", ConfigErrorKind::INVALID_VALUE,
                             key_canary_book_filled_field),
          "book members must differ");
    check(vocabulary_refused(key_canary_poll_interval_ms, "999", ConfigErrorKind::OUT_OF_RANGE,
                             key_canary_poll_interval_ms),
          "poll interval below 1000 ms refused");
    check(vocabulary_refused(key_canary_state_timeout_ms, "60001", ConfigErrorKind::OUT_OF_RANGE,
                             key_canary_state_timeout_ms),
          "state timeout above 60000 ms refused");
    {
        MapConfigSource source;
        set_canary_vocabulary(source);
        source.set(std::string{key_canary_poll_interval_ms}, "5000");
        check(std::holds_alternative<CanaryVocabulary>(load_canary_vocabulary(source)),
              "interval equal to the timeout accepted");
        source.set(std::string{key_canary_state_timeout_ms}, "4000");
        const auto loaded = load_canary_vocabulary(source);
        const auto* e = std::get_if<ConfigError>(&loaded);
        check(e != nullptr && e->kind == ConfigErrorKind::OUT_OF_RANGE &&
                  e->key == key_canary_state_timeout_ms,
              "timeout below the interval refused");
    }
    check(vocabulary_refused(key_canary_tag_prefix, "ABCDEFG", ConfigErrorKind::INVALID_VALUE,
                             key_canary_tag_prefix),
          "tag prefix above 6 characters refused");
    check(vocabulary_refused(key_canary_place_side_buy_value, "BUY ME",
                             ConfigErrorKind::INVALID_VALUE, key_canary_place_side_buy_value),
          "side value must be a protocol identifier");

    check(make_canary_tag("CN", 98765) == std::string{"CN98765"}, "tag composed");
    check(make_canary_tag("CN", 123456789012345678ULL) == std::string{"CN56789012345678"},
          "tag suffix is the seed modulo 10^14");
    check(make_canary_tag("ABCDEF", 99999999999999ULL)->size() == max_canary_tag_size,
          "longest tag is 20");
    check(!make_canary_tag("ABCDEFG", 1) && !make_canary_tag("", 1) && !make_canary_tag("A-B", 1),
          "invalid prefixes refused");
}

// ---------------------------------------------------------------------------
// Response reads
// ---------------------------------------------------------------------------

std::optional<CanaryBookEntry> book_entry(std::string_view body)
{
    const std::vector<std::string> path{"result"};
    auto read = read_canary_book(body, path, vocabulary(), tag);
    if (auto* e = std::get_if<CanaryBookEntry>(&read)) {
        return *e;
    }
    return std::nullopt;
}

std::optional<JsonPathError> book_error(std::string_view body)
{
    const std::vector<std::string> path{"result"};
    auto read = read_canary_book(body, path, vocabulary(), tag);
    if (auto* e = std::get_if<JsonPathError>(&read)) {
        return *e;
    }
    return std::nullopt;
}

void test_reads()
{
    auto e = book_entry(book_open);
    check(e && e->state == CanaryOrderState::OPEN && e->filled == 0 && e->order_id &&
              e->order_id->text == "7001" && e->order_id->numeric,
          "open entry read");
    e = book_entry(book_with("S_NEW", R"("0")", R"("A-77")"));
    check(e && e->state == CanaryOrderState::OPEN && e->order_id && e->order_id->text == "A-77" &&
              !e->order_id->numeric,
          "second open status, filled as a digit string, string order id");
    check(book_entry(book_cancelled)->state == CanaryOrderState::CANCELLED, "cancelled");
    check(book_entry(book_with("S_REJ", "0"))->state == CanaryOrderState::REJECTED, "rejected");
    check(book_entry(book_with("S_FILL", "50"))->state == CanaryOrderState::FILLED, "filled");
    check(book_entry(book_pending)->state == CanaryOrderState::PENDING,
          "unlisted status is pending");
    check(book_entry(book_with("S_OPEN", "25"))->filled == 25, "partial fill read");
    check(book_entry(book_absent)->state == CanaryOrderState::ABSENT, "no tagged entry is absent");
    check(book_entry(R"({"result":[]})")->state == CanaryOrderState::ABSENT,
          "empty book is absent");
    check(book_entry(R"({"result":[1,"x",null,{"tg":7}]})")->state == CanaryOrderState::ABSENT,
          "non-object entries and non-string tags are skipped");
    const std::string twice = R"({"result":[{"tg":"CN98765","oid":1,"st":"S_OPEN","fq":0},)"
                              R"({"tg":"CN98765","oid":2,"st":"S_OPEN","fq":0}]})";
    check(book_entry(twice)->state == CanaryOrderState::AMBIGUOUS,
          "two tagged entries are ambiguous");

    check(book_error(R"({"result":{}})") == JsonPathError::WRONG_TYPE, "book not an array");
    check(book_error(R"({"other":[]})") == JsonPathError::NOT_FOUND, "book missing");
    check(book_error(R"({"result":[{"tg":"CN98765","fq":0}]})") == JsonPathError::NOT_FOUND,
          "status missing");
    check(book_error(R"({"result":[{"tg":"CN98765","st":3,"fq":0}]})") == JsonPathError::WRONG_TYPE,
          "status not a string");
    check(book_error(book_with("S_OPEN", "-1")) == JsonPathError::VALUE_INVALID,
          "negative fill refused");
    check(book_error(book_with("S_OPEN", "1.5")) == JsonPathError::VALUE_INVALID,
          "fractional fill refused");
    check(book_error(book_with("S_OPEN", "0", "-3")) == JsonPathError::VALUE_INVALID,
          "negative order id");
    check(book_error(R"({"result":[}])") == JsonPathError::MALFORMED, "malformed");
    check(book_error(R"({"result":[],"result":[]})") == JsonPathError::MALFORMED,
          "duplicate member");
    check(book_error(R"({"result":[]} x)") == JsonPathError::MALFORMED, "trailing text");
    check(book_error(std::string(18, '[') + std::string(18, ']')) == JsonPathError::TOO_DEEP,
          "too deep");

    const CanaryVocabulary v = vocabulary();
    const auto id = read_canary_order_id(place_ok, v);
    check(std::holds_alternative<CanaryOrderId>(id) && std::get<CanaryOrderId>(id).text == "7001",
          "placement order id read");
    const auto missing = read_canary_order_id(R"({"result":{}})", v);
    check(std::get_if<JsonPathError>(&missing) != nullptr &&
              std::get<JsonPathError>(missing) == JsonPathError::NOT_FOUND,
          "placement order id missing");
    const auto bad = read_canary_order_id(R"({"result":{"oid":"a b"}})", v);
    check(std::get_if<JsonPathError>(&bad) != nullptr &&
              std::get<JsonPathError>(bad) == JsonPathError::VALUE_INVALID,
          "order id with a space refused");
    const auto object = read_canary_order_id(R"({"result":{"oid":{}}})", v);
    check(std::get_if<JsonPathError>(&object) != nullptr &&
              std::get<JsonPathError>(object) == JsonPathError::WRONG_TYPE,
          "order id object refused");
}

// ---------------------------------------------------------------------------
// Requests
// ---------------------------------------------------------------------------

void test_requests()
{
    const CanaryPlan p = plan();
    const std::optional<std::string> body = CanaryDrill::compose_place_body(p);
    check(body == std::string{R"({"ins":4242,"sd":"SYN_BUY","q":50,"px":19.25,"tg":"CN98765",)"
                              R"("seg":"SEGA","prd":"PRDA","dq":0})"},
          "placement body: BUY, one lot, limit, tag, static members");

    const auto del = CanaryDrill::compose_cancel(p, CanaryOrderId{"7001", true});
    check(del && del->first == "https://api.example.com/v1/s/pull?oid=7001&tg=CN98765" &&
              del->second.empty(),
          "DELETE cancel carries the query");

    CanaryPlan post = plan();
    post.vocabulary.cancel_method = HttpMethod::POST;
    post.vocabulary.cancel_tag_param.reset();
    const auto numeric = CanaryDrill::compose_cancel(post, CanaryOrderId{"7001", true});
    check(numeric && numeric->first == "https://api.example.com/v1/s/pull" &&
              numeric->second == R"({"oid":7001})",
          "POST cancel body with a numeric id");
    const auto text = CanaryDrill::compose_cancel(post, CanaryOrderId{"A-77", false});
    check(text && text->second == R"({"oid":"A-77"})", "POST cancel body with a string id");
}

// ---------------------------------------------------------------------------
// Sequence
// ---------------------------------------------------------------------------

void test_pass()
{
    Run run;
    happy_start(run.rest);
    run.rest.respond(canary_operation_book, 200, book_pending);
    run.rest.respond(canary_operation_book, 200, book_open);
    run.rest.respond(canary_operation_book, 200, book_cancelled);
    run.rest.respond(canary_operation_cancel, 200, "{}");
    const CanaryReport r = run.go();
    check(r.outcome == CanaryOutcome::PASS && !r.trip, "PASS, latch armed");
    for (std::uint8_t s = 0; s < 5; ++s) {
        check(step_is(r, static_cast<CanaryStep>(s), DrillStepResult::PASS),
              "step passed: " + std::string{to_string(static_cast<CanaryStep>(s))});
    }
    check(r.steps[2].polls == 2U && r.steps[2].observed == CanaryOrderState::OPEN &&
              r.steps[2].filled == 0U,
          "open confirmed on the second poll");
    check(r.steps[4].observed == CanaryOrderState::CANCELLED && r.steps[4].filled == 0U,
          "cancelled, filled 0");
    check(run.rest.count(canary_operation_place) == 1, "exactly one placement");
    check(run.rest.count(canary_operation_cancel) == 1, "exactly one cancel");

    const HttpRequest* place = run.rest.first(canary_operation_place);
    check(place != nullptr && place->method == HttpMethod::POST &&
              place->target == "https://api.example.com/v1/s/put" &&
              contains(place->body, R"("sd":"SYN_BUY")") && contains(place->body, R"("q":50,)") &&
              !contains(place->body, cred_a) && !contains(place->body, session_value),
          "placement: POST, BUY, one lot, no credential in the body");
    bool token_header = false;
    for (const HttpHeader& h : place != nullptr ? place->headers : std::vector<HttpHeader>{}) {
        token_header = token_header || (h.name == "X-Synth-Auth" && h.value == session_value);
    }
    check(token_header, "placement carries the session token header");
    const HttpRequest* cancel = run.rest.first(canary_operation_cancel);
    check(cancel != nullptr && cancel->method == HttpMethod::DELETE_ &&
              cancel->target == "https://api.example.com/v1/s/pull?oid=7001&tg=CN98765",
          "cancel: DELETE with the order id from the placement");
    const HttpRequest* session = run.rest.first(canary_operation_session);
    check(session != nullptr && session->headers.size() == 1 && contains(session->body, cred_a) &&
              contains(session->body, cred_b),
          "session: the credentials only in the session body");
    check(run.rest.first(canary_operation_book)->method == HttpMethod::GET, "book read with GET");
}

void test_session_and_place_failures()
{
    {
        Run run;
        run.rest.respond(canary_operation_session, 401, R"({"e":"TOKSYN9"})");
        const CanaryReport r = run.go();
        check(r.outcome == CanaryOutcome::FAIL &&
                  step_is(r, CanaryStep::SESSION, DrillStepResult::FAIL,
                          CanaryError::HTTP_STATUS_UNEXPECTED) &&
                  step_is(r, CanaryStep::PLACE, DrillStepResult::SKIPPED),
              "session refused: FAIL, nothing placed");
        check(run.rest.requests.size() == 1 && !run.latch.placement_claimed(),
              "only the session request");
    }
    {
        Run run;
        run.rest.respond(canary_operation_session, 200, R"({"result":{}})");
        const CanaryReport r = run.go();
        check(step_is(r, CanaryStep::SESSION, DrillStepResult::FAIL, CanaryError::FIELD_MISSING) &&
                  run.rest.requests.size() == 1,
              "session token missing: FAIL, nothing placed");
    }
    {
        Run run;
        run.rest.respond(canary_operation_session, 200, std::string{session_ok});
        run.rest.fail(canary_operation_place, TransportFailure::NOT_SENT);
        const CanaryReport r = run.go();
        check(r.outcome == CanaryOutcome::FAIL && !r.trip &&
                  step_is(r, CanaryStep::PLACE, DrillStepResult::FAIL,
                          CanaryError::TRANSPORT_NOT_SENT) &&
                  step_is(r, CanaryStep::CONFIRM_OPEN, DrillStepResult::SKIPPED),
              "placement NOT_SENT: FAIL without a book read");
        check(run.rest.count(canary_operation_book) == 0, "no book read after NOT_SENT");
    }
    {
        // The venue refused the request and the book never shows the order.
        Run run;
        run.rest.respond(canary_operation_session, 200, std::string{session_ok});
        run.rest.respond(canary_operation_place, 400, R"({"e":"bad"})");
        run.rest.respond(canary_operation_book, 200, book_absent);
        const CanaryReport r = run.go();
        check(r.outcome == CanaryOutcome::FAIL && !r.trip &&
                  step_is(r, CanaryStep::PLACE, DrillStepResult::FAIL,
                          CanaryError::HTTP_STATUS_UNEXPECTED) &&
                  step_is(r, CanaryStep::CONFIRM_OPEN, DrillStepResult::FAIL,
                          CanaryError::STATE_TIMEOUT) &&
                  step_is(r, CanaryStep::CANCEL, DrillStepResult::SKIPPED),
              "placement 400, book absent: FAIL, no cancel");
        check(r.steps[2].polls == 6U && r.steps[2].observed == CanaryOrderState::ABSENT,
              "book polled for the whole state timeout");
    }
    {
        // A 5xx is not a refusal: the order may exist but its id is unknown.
        Run run;
        run.rest.respond(canary_operation_session, 200, std::string{session_ok});
        run.rest.respond(canary_operation_place, 503, "{}");
        run.rest.respond(canary_operation_book, 200, book_absent);
        const CanaryReport r = run.go();
        check(r.outcome == CanaryOutcome::MANUAL_ACTION_REQUIRED &&
                  r.trip == CanaryTripCause::PLACEMENT_UNCERTAIN &&
                  step_is(r, CanaryStep::CANCEL, DrillStepResult::FAIL,
                          CanaryError::ORDER_ID_UNKNOWN),
              "placement 503, book absent: MANUAL_ACTION_REQUIRED");
    }
    {
        // Outcome unknown, but the order shows up: it is cancelled by the
        // book's order id.
        Run run;
        run.rest.respond(canary_operation_session, 200, std::string{session_ok});
        run.rest.fail(canary_operation_place, TransportFailure::OUTCOME_UNKNOWN);
        run.rest.respond(canary_operation_book, 200, book_with("S_OPEN", "0", "8123"));
        run.rest.respond(canary_operation_book, 200, book_with("S_CXL", "0", "8123"));
        run.rest.respond(canary_operation_cancel, 200, "{}");
        const CanaryReport r = run.go();
        check(r.outcome == CanaryOutcome::FAIL && r.trip == CanaryTripCause::PLACEMENT_UNCERTAIN &&
                  step_is(r, CanaryStep::CONFIRM_OPEN, DrillStepResult::PASS) &&
                  step_is(r, CanaryStep::CONFIRM_CANCELLED, DrillStepResult::PASS),
              "uncertain placement found and cancelled: FAIL (safe), latch tripped");
        const HttpRequest* cancel = run.rest.first(canary_operation_cancel);
        check(cancel != nullptr && contains(cancel->target, "oid=8123"),
              "cancel uses the book's order id");
    }
    {
        // The placement and the book disagree on the order id.
        Run run;
        happy_start(run.rest);
        run.rest.respond(canary_operation_book, 200, book_with("S_OPEN", "0", "9999"));
        const CanaryReport r = run.go();
        check(r.outcome == CanaryOutcome::MANUAL_ACTION_REQUIRED &&
                  r.trip == CanaryTripCause::ORDER_AMBIGUOUS &&
                  run.rest.count(canary_operation_cancel) == 0,
              "order id mismatch: MANUAL_ACTION_REQUIRED, no blind cancel");
    }
}

void test_open_and_cancel_paths()
{
    {
        Run run;
        happy_start(run.rest);
        run.rest.respond(canary_operation_book, 200, book_with("S_REJ", "0"));
        const CanaryReport r = run.go();
        check(r.outcome == CanaryOutcome::FAIL &&
                  step_is(r, CanaryStep::CONFIRM_OPEN, DrillStepResult::FAIL,
                          CanaryError::ORDER_REJECTED) &&
                  run.rest.count(canary_operation_cancel) == 0,
              "rejected: FAIL, nothing to cancel");
    }
    {
        Run run;
        happy_start(run.rest);
        run.rest.respond(canary_operation_book, 200, book_with("S_OPEN", "25"));
        run.rest.respond(canary_operation_book, 200, book_with("S_CXL", "25"));
        run.rest.respond(canary_operation_cancel, 200, "{}");
        const CanaryReport r = run.go();
        check(r.outcome == CanaryOutcome::MANUAL_ACTION_REQUIRED &&
                  r.trip == CanaryTripCause::FILL_DETECTED &&
                  step_is(r, CanaryStep::CONFIRM_OPEN, DrillStepResult::FAIL,
                          CanaryError::ORDER_FILLED) &&
                  run.rest.count(canary_operation_cancel) == 1,
              "partial fill: remainder cancelled, MANUAL_ACTION_REQUIRED");
    }
    {
        Run run;
        happy_start(run.rest);
        run.rest.respond(canary_operation_book, 200, book_with("S_FILL", "50"));
        const CanaryReport r = run.go();
        check(r.outcome == CanaryOutcome::MANUAL_ACTION_REQUIRED &&
                  step_is(r, CanaryStep::CANCEL, DrillStepResult::SKIPPED) &&
                  run.rest.count(canary_operation_cancel) == 0,
              "full fill: MANUAL_ACTION_REQUIRED, nothing left to cancel");
    }
    {
        // Never confirmed OPEN: cancelled anyway, and the cancel confirmed.
        Run run;
        happy_start(run.rest);
        // Pending for the whole open window (6 polls), then cancelled.
        for (int i = 0; i < 6; ++i) {
            run.rest.respond(canary_operation_book, 200, book_pending);
        }
        run.rest.respond(canary_operation_book, 200, book_cancelled);
        run.rest.respond(canary_operation_cancel, 200, "{}");
        const CanaryReport r = run.go();
        check(r.outcome == CanaryOutcome::FAIL && r.trip == CanaryTripCause::OPEN_NOT_CONFIRMED &&
                  step_is(r, CanaryStep::CONFIRM_OPEN, DrillStepResult::FAIL,
                          CanaryError::STATE_TIMEOUT) &&
                  step_is(r, CanaryStep::CANCEL, DrillStepResult::PASS) &&
                  step_is(r, CanaryStep::CONFIRM_CANCELLED, DrillStepResult::PASS),
              "open not confirmed: cancelled anyway, FAIL (safe)");
    }
    {
        Run run;
        happy_start(run.rest);
        run.rest.respond(canary_operation_book, 200, book_open);
        run.rest.respond(canary_operation_book, 200, book_cancelled);
        run.rest.respond(canary_operation_cancel, 500, "{}");
        const CanaryReport r = run.go();
        check(r.outcome == CanaryOutcome::FAIL && r.trip == CanaryTripCause::CANCEL_FAILED &&
                  step_is(r, CanaryStep::CANCEL, DrillStepResult::FAIL,
                          CanaryError::HTTP_STATUS_UNEXPECTED) &&
                  step_is(r, CanaryStep::CONFIRM_CANCELLED, DrillStepResult::PASS),
              "cancel answered 500 but the book shows cancelled: FAIL (safe)");
    }
    {
        Run run;
        happy_start(run.rest);
        run.rest.respond(canary_operation_book, 200, book_open);
        run.rest.fail(canary_operation_cancel, TransportFailure::OUTCOME_UNKNOWN);
        const CanaryReport r = run.go();
        check(r.outcome == CanaryOutcome::MANUAL_ACTION_REQUIRED &&
                  r.trip == CanaryTripCause::CANCEL_FAILED &&
                  step_is(r, CanaryStep::CONFIRM_CANCELLED, DrillStepResult::FAIL,
                          CanaryError::STATE_TIMEOUT) &&
                  r.steps[4].observed == CanaryOrderState::OPEN,
              "cancel outcome unknown and the order stays open: MANUAL_ACTION_REQUIRED");
    }
    {
        Run run;
        happy_start(run.rest);
        run.rest.respond(canary_operation_book, 200, book_open);
        run.rest.respond(canary_operation_book, 200, book_with("S_FILL", "50"));
        run.rest.respond(canary_operation_cancel, 200, "{}");
        const CanaryReport r = run.go();
        check(r.outcome == CanaryOutcome::MANUAL_ACTION_REQUIRED &&
                  r.trip == CanaryTripCause::FILL_DETECTED &&
                  step_is(r, CanaryStep::CONFIRM_CANCELLED, DrillStepResult::FAIL,
                          CanaryError::ORDER_FILLED),
              "filled before the cancel took effect: MANUAL_ACTION_REQUIRED");
    }
    {
        // Book reads that fail are retried until the timeout.
        Run run;
        happy_start(run.rest);
        run.rest.respond(canary_operation_book, 503, "{}");
        run.rest.respond(canary_operation_book, 200, R"({"result":[}])");
        run.rest.respond(canary_operation_book, 200, book_open);
        run.rest.respond(canary_operation_book, 200, book_cancelled);
        run.rest.respond(canary_operation_cancel, 200, "{}");
        const CanaryReport r = run.go();
        check(r.outcome == CanaryOutcome::PASS && r.steps[2].polls == 3U,
              "failed book reads retried, then PASS");
    }
}

void test_latch()
{
    CanaryLatch latch;
    check(!latch.tripped() && latch.claim_placement() && !latch.claim_placement(),
          "one placement claim only");
    latch.trip(CanaryTripCause::CANCEL_FAILED);
    latch.trip(CanaryTripCause::FILL_DETECTED);
    check(latch.tripped() && latch.cause() == CanaryTripCause::CANCEL_FAILED,
          "first trip cause kept");

    CanaryLatch tripped;
    tripped.trip(CanaryTripCause::UNEXPECTED_STATE);
    check(!tripped.claim_placement(), "a tripped latch refuses the placement");

    Run run;
    run.latch.trip(CanaryTripCause::UNEXPECTED_STATE);
    happy_start(run.rest);
    const CanaryReport r = run.go();
    check(r.outcome == CanaryOutcome::FAIL &&
              step_is(r, CanaryStep::PLACE, DrillStepResult::FAIL, CanaryError::LATCH_TRIPPED) &&
              run.rest.count(canary_operation_place) == 0,
          "drill with a tripped latch places nothing");

    // The drill checks the envelope itself: a plan outside it sends nothing.
    Run outside;
    happy_start(outside.rest);
    CanaryPlan p = plan();
    p.order.limit_paise = 1990;
    const CanaryReport o = outside.go(p);
    check(o.outcome == CanaryOutcome::FAIL && outside.rest.requests.empty() &&
              step_is(o, CanaryStep::SESSION, DrillStepResult::SKIPPED),
          "plan outside the envelope: no request at all");
}

// ---------------------------------------------------------------------------
// Command-line driver
// ---------------------------------------------------------------------------

void test_cli_refusals()
{
    {
        FakeEnvironment env;
        check(run_cli(env, {}) == canary_exit_refused && env.touches() == 0,
              "no arguments: exit 2, no touch");
    }
    {
        FakeEnvironment env;
        check(run_cli(env, without(full_args(), "--execute-canary")) == canary_exit_refused &&
                  env.touches() == 0 && contains(env.all_output(), "guard=EXECUTE_FLAG_MISSING"),
              "guard refused: exit 2, no credential read, no transport");
    }
    {
        FakeEnvironment env;
        check(run_cli(env, replaced(full_args(), "--limit-price", "--limit-price=19.50")) ==
                      canary_exit_refused &&
                  env.touches() == 0 &&
                  contains(env.all_output(), "envelope=DISTANCE_BELOW_MIN_TICKS"),
              "envelope refused: exit 2, no touch");
    }
    {
        FakeEnvironment env;
        check(run_cli(env, replaced(full_args(), "--limit-price", "--limit-price=100.00")) ==
                      canary_exit_refused &&
                  env.touches() == 0 &&
                  contains(env.all_output(), "envelope=DISTANCE_BELOW_MIN_TICKS"),
              "limit above the bid: exit 2, no touch");
    }
    {
        FakeEnvironment env;
        std::vector<std::string> args = replaced(full_args(), "--best-bid", "--best-bid=110.00");
        args = replaced(args, "--limit-price", "--limit-price=100.25");
        check(run_cli(env, args) == canary_exit_refused && env.touches() == 0 &&
                  contains(env.all_output(), "envelope=PREMIUM_ABOVE_CAP"),
              "premium above the cap: exit 2, no touch");
    }
    {
        FakeEnvironment env;
        env.config = MapConfigSource{};
        lt_test::set_recommended_limits(env.config);
        set_session_vocabulary(env.config);
        check(run_cli(env, full_args()) == canary_exit_setup_failed && env.touches() == 0 &&
                  contains(env.all_output(), "config_error=MISSING"),
              "order vocabulary missing: exit 3, no credential read");
    }
    {
        FakeEnvironment env;
        env.credential_failure =
            DrillCredentialFailure{DrillCredentialError::NOT_SCRUBBED, "CANARY_REST_APP_KEY"};
        check(run_cli(env, full_args()) == canary_exit_setup_failed && env.transports == 0 &&
                  contains(env.all_output(),
                           "credential_error=NOT_SCRUBBED variable=CANARY_REST_APP_KEY"),
              "credential not scrubbed: exit 3, no transport");
    }
    {
        FakeEnvironment env;
        env.startup_failure = StartupError{StartupErrorKind::SESSION_FAILED, 12029};
        check(run_cli(env, full_args()) == canary_exit_setup_failed && env.rest.requests.empty(),
              "transport start-up failure: exit 3, nothing sent");
    }
}

void test_cli_run_and_redaction()
{
    {
        FakeEnvironment env;
        happy_start(env.rest);
        env.rest.respond(canary_operation_book, 200, book_open);
        env.rest.respond(canary_operation_book, 200, book_cancelled);
        env.rest.respond(canary_operation_cancel, 200, "{}");
        check(run_cli(env, full_args()) == canary_exit_pass, "full canary: exit 0");
        check(env.credential_reads == 1 && env.transports == 1,
              "credentials read once, one transport");
        check(
            env.out_lines ==
                std::vector<std::string>{
                    "canary envelope=PASS premium_paise=96250 distance_ticks=15 distance_paise=75",
                    "canary step=SESSION result=PASS http_status=200 latency_ms=25",
                    "canary step=PLACE result=PASS http_status=200 latency_ms=25",
                    "canary step=CONFIRM_OPEN result=PASS http_status=200 window_ms=25 polls=1 "
                    "observed=OPEN "
                    "filled_qty=0",
                    "canary step=CANCEL result=PASS http_status=200 latency_ms=25",
                    "canary step=CONFIRM_CANCELLED result=PASS http_status=200 window_ms=25 "
                    "polls=1 "
                    "observed=CANCELLED filled_qty=0",
                    "canary summary=PASS steps=5 failed=0 skipped=0 latch=ARMED"},
            "report lines");
        check(env.err_lines.empty(), "nothing on stderr");

        // H10: nothing outside the allow-list reaches either stream.
        const std::string all = env.all_output();
        for (const std::string_view forbidden :
             {cred_a, cred_b, session_value, gate_id, tag, std::string_view{"7001"},
              std::string_view{"4242"}, std::string_view{"example"}, session_path, orders_path,
              place_path, cancel_path, std::string_view{"SYN_BUY"}, std::string_view{"S_OPEN"},
              std::string_view{"S_CXL"}, std::string_view{"X-Synth-Auth"},
              std::string_view{"19.25"}, std::string_view{"20.00"}}) {
            check(!contains(all, forbidden), "not printed: " + std::string{forbidden});
        }
    }
    {
        FakeEnvironment env;
        happy_start(env.rest);
        env.rest.respond(canary_operation_book, 200, book_open);
        env.rest.fail(canary_operation_cancel, TransportFailure::OUTCOME_UNKNOWN);
        check(run_cli(env, full_args()) == canary_exit_manual_action, "order left open: exit 4");
        check(!env.out_lines.empty() && env.out_lines.back() ==
                                            "canary summary=MANUAL_ACTION_REQUIRED steps=5 "
                                            "failed=2 skipped=0 latch=TRIPPED "
                                            "trip=CANCEL_FAILED",
              "manual summary line");
        check(!env.err_lines.empty() &&
                  env.err_lines.back().starts_with("canary MANUAL_ACTION_REQUIRED:"),
              "manual-action notice on stderr");
        check(!contains(env.all_output(), "7001") && !contains(env.all_output(), tag),
              "order id and tag not printed");
    }
    {
        FakeEnvironment env;
        happy_start(env.rest);
        env.rest.respond(canary_operation_book, 200, book_with("S_REJ", "0"));
        check(run_cli(env, full_args()) == canary_exit_failed, "rejected: exit 1");
    }
}

// ---------------------------------------------------------------------------
// Credentials from the environment (synthetic variable names only)
// ---------------------------------------------------------------------------

constexpr DrillCredentialNames synthetic_names{
    "LT_TEST_CANARY_CRED_A", "LT_TEST_CANARY_CRED_B", {}, {}};

void test_environment_credentials()
{
    check(canary_credential_names.rest_app_key == "CANARY_REST_APP_KEY" &&
              canary_credential_names.rest_secret_key == "CANARY_REST_SECRET_KEY",
          "canary credential variable names");
    check(_putenv_s("LT_TEST_CANARY_CRED_A", "synthetic-a-11") == 0 &&
              _putenv_s("LT_TEST_CANARY_CRED_B", "synthetic-b-12") == 0,
          "set synthetic variables");
    auto taken = take_drill_rest_credentials(synthetic_names);
    check(std::holds_alternative<DrillRestCredentials>(taken), "pair read");
    if (auto* c = std::get_if<DrillRestCredentials>(&taken)) {
        check(CredentialTestPeer::view(c->app_key) == "synthetic-a-11" &&
                  CredentialTestPeer::view(c->secret_key) == "synthetic-b-12",
              "pair values");
    }
    check(!environment_has("LT_TEST_CANARY_CRED_A") && !environment_has("LT_TEST_CANARY_CRED_B"),
          "both variables scrubbed from the environment");

    check(_putenv_s("LT_TEST_CANARY_CRED_A", "has space") == 0 &&
              _putenv_s("LT_TEST_CANARY_CRED_B", "synthetic-b-12") == 0,
          "set one invalid variable");
    auto invalid = take_drill_rest_credentials(synthetic_names);
    const auto* f = std::get_if<DrillCredentialFailure>(&invalid);
    check(f != nullptr && f->kind == DrillCredentialError::INVALID &&
              f->variable == "LT_TEST_CANARY_CRED_A" && !environment_has("LT_TEST_CANARY_CRED_A") &&
              !environment_has("LT_TEST_CANARY_CRED_B"),
          "invalid variable named, both scrubbed");
}

}  // namespace

int main()
{
    test_prices();
    test_envelope();
    test_arguments();
    test_guard();
    test_vocabulary();
    test_reads();
    test_requests();
    test_pass();
    test_session_and_place_failures();
    test_open_and_cancel_paths();
    test_latch();
    test_cli_refusals();
    test_cli_run_and_redaction();
    test_environment_credentials();
    return lt_test::finish("test_canary_drill");
}
