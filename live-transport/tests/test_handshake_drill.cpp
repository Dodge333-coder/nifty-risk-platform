// The off-hours handshake drill at its offline boundaries (LIVE-TR-002;
// ADR-0005 H4-H10):
// - command-line parsing, scheme and path refusals, and the guard;
// - the injected REST vocabulary and the strict JSON path reads;
// - the drill steps against in-memory ports, including the transport and
//   feed timeout paths, on a fake clock;
// - the command-line driver: a refused guard reads no credential and creates
//   no transport, and nothing outside the H10 allow-list is printed.
// No socket is opened and no request reaches a network stack. Hosts are RFC
// 2606 reserved names; every credential, name, and value is synthetic.

#include "test_support.hpp"

#include <live_transport/handshake_drill.hpp>

#include <cstdlib>
#include <deque>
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
constexpr std::string_view feed_uri = "wss://stream.example.net/feed?v=4";
constexpr std::string_view session_path = "/s/login";
constexpr std::string_view orders_path = "/s/book";
constexpr std::string_view gate_id = "GATE-SYNTH-7";
constexpr std::string_view cred_a = "SYNAPPK1";
constexpr std::string_view cred_b = R"(q"b\c)";
constexpr std::string_view session_value = "TOKSYN9";
constexpr std::string_view feed_client = "SYNCLI3";
constexpr std::string_view feed_value = "SYNFEEDV4";

std::vector<std::string_view> view_of(const std::vector<std::string>& args)
{
    return {args.begin(), args.end()};
}

std::vector<std::string> full_args()
{
    return {"--execute-drill",
            "--auth-id=" + std::string{gate_id},
            "--rest-base-uri=" + std::string{base_uri},
            "--session-path=" + std::string{session_path},
            "--orders-path=" + std::string{orders_path},
            "--feed-uri=" + std::string{feed_uri},
            "--feed-sub-payload=TICKER:1:101,2:202",
            "--feed-timeout-ms=200"};
}

std::variant<DrillOptions, DrillArgFailure> parse(const std::vector<std::string>& args)
{
    const std::vector<std::string_view> views = view_of(args);
    return parse_drill_arguments(views);
}

bool refused_with(const std::vector<std::string>& args, DrillArgError kind,
                  std::size_t argument = static_cast<std::size_t>(-1),
                  std::string_view flag = {})
{
    const auto result = parse(args);
    const auto* f = std::get_if<DrillArgFailure>(&result);
    if (f == nullptr || f->kind != kind) {
        return false;
    }
    if (argument != static_cast<std::size_t>(-1) && f->argument != argument) {
        return false;
    }
    return flag.empty() || f->flag == flag;
}

void set_drill_vocabulary(MapConfigSource& source)
{
    source.set(std::string{key_drill_session_app_key_field}, "fa");
    source.set(std::string{key_drill_session_secret_field}, "fs");
    source.set(std::string{key_drill_session_static_fields}, "src:WB");
    source.set(std::string{key_drill_token_path}, "result.tok");
    source.set(std::string{key_drill_auth_header}, "X-Synth-Auth");
    source.set(std::string{key_drill_orders_array_path}, "result");
}

// Limits, the drill vocabulary, and the synthetic feed vocabulary.
MapConfigSource full_environment()
{
    MapConfigSource source = lt_test::synthetic_dhan_source();
    lt_test::set_recommended_limits(source);
    set_drill_vocabulary(source);
    return source;
}

DrillRestVocabulary vocabulary()
{
    MapConfigSource source;
    set_drill_vocabulary(source);
    return std::get<DrillRestVocabulary>(load_drill_rest_vocabulary(source));
}

DrillRestCredentials rest_credentials()
{
    return DrillRestCredentials{std::move(*Credential::create(std::string{cred_a})),
                                std::move(*Credential::create(std::string{cred_b}))};
}

WinDhanFeedTransport::Credentials feed_credentials()
{
    return WinDhanFeedTransport::Credentials{std::move(*Credential::create(std::string{feed_client})),
                                             std::move(*Credential::create(std::string{feed_value}))};
}

// ---------------------------------------------------------------------------
// Fakes
// ---------------------------------------------------------------------------

class FakeClock final : public DrillClock {
  public:
    std::chrono::steady_clock::time_point now() noexcept override { return now_; }
    void sleep_for(milliseconds d) noexcept override
    {
        now_ += d;
        slept_ += d;
    }
    void advance(milliseconds d) noexcept { now_ += d; }
    [[nodiscard]] milliseconds slept() const noexcept { return slept_; }

  private:
    std::chrono::steady_clock::time_point now_{};
    milliseconds slept_{0};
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

class FakeFeed final : public DhanFeedTransportPort {
  public:
    DhanFeedOpenStatus open(const DhanFeedSubscription& subscription) noexcept override
    {
        ++opens;
        opened_with = subscription;
        return open_status;
    }
    std::optional<DhanFeedFrame> poll() noexcept override
    {
        ++polls;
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

    void push(DhanFeedFrameKind kind, std::vector<std::uint8_t> payload = {})
    {
        frames.push_back(DhanFeedFrame{kind, std::move(payload)});
    }

    DhanFeedOpenStatus open_status{DhanFeedOpenStatus::STARTED};
    std::deque<DhanFeedFrame> frames;
    std::optional<DhanFeedSubscription> opened_with;
    int opens{0};
    int polls{0};
    int closes{0};
};

// Forwards to a test-owned fake, so the test can inspect it after the
// driver has released the transport.
class RestProxy final : public HttpTransportPort {
  public:
    explicit RestProxy(FakeRest& target) : target_{target} {}
    HttpResult send(const HttpRequest& request) noexcept override { return target_.send(request); }

  private:
    FakeRest& target_;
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

class FakeEnvironment final : public DrillEnvironment {
  public:
    FakeEnvironment() : rest{fake_clock} {}

    const ConfigSource& configuration() noexcept override { return config; }

    std::variant<DrillRestCredentials, DrillCredentialFailure> take_rest_credentials() noexcept override
    {
        ++rest_credential_reads;
        if (rest_credential_failure) {
            return *rest_credential_failure;
        }
        return rest_credentials();
    }

    std::variant<WinDhanFeedTransport::Credentials, DrillCredentialFailure>
    take_feed_credentials() noexcept override
    {
        ++feed_credential_reads;
        return feed_credentials();
    }

    std::variant<std::unique_ptr<HttpTransportPort>, StartupError>
    make_rest_transport(const RestConfig& /*config*/) noexcept override
    {
        ++rest_transports;
        if (rest_startup_failure) {
            return *rest_startup_failure;
        }
        return std::unique_ptr<HttpTransportPort>{std::make_unique<RestProxy>(rest)};
    }

    std::variant<std::unique_ptr<DhanFeedTransportPort>, StartupError>
    make_feed_transport(const StreamConfig& /*config*/, DhanVocabulary /*vocabulary*/,
                        WinDhanFeedTransport::Credentials /*credentials*/) noexcept override
    {
        ++feed_transports;
        return std::unique_ptr<DhanFeedTransportPort>{std::make_unique<FeedProxy>(feed)};
    }

    DrillClock& clock() noexcept override { return fake_clock; }

    void out(std::string_view line) noexcept override { out_lines.emplace_back(line); }
    void err(std::string_view line) noexcept override { err_lines.emplace_back(line); }

    [[nodiscard]] int touches() const noexcept
    {
        return rest_credential_reads + feed_credential_reads + rest_transports + feed_transports;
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
    FakeFeed feed;
    std::optional<DrillCredentialFailure> rest_credential_failure;
    std::optional<StartupError> rest_startup_failure;
    int rest_credential_reads{0};
    int feed_credential_reads{0};
    int rest_transports{0};
    int feed_transports{0};
    std::vector<std::string> out_lines;
    std::vector<std::string> err_lines;
};

int run_cli(FakeEnvironment& env, const std::vector<std::string>& args)
{
    const std::vector<std::string_view> views = view_of(args);
    return run_drill_cli(views, env);
}

bool contains(std::string_view haystack, std::string_view needle)
{
    return haystack.find(needle) != std::string_view::npos;
}

// ---------------------------------------------------------------------------
// Command line
// ---------------------------------------------------------------------------

void test_arguments_accepted()
{
    const auto result = parse(full_args());
    const auto* o = std::get_if<DrillOptions>(&result);
    check(o != nullptr, "full command line accepted");
    if (o == nullptr) {
        return;
    }
    check(o->execute && o->auth_id == gate_id, "guard flags read");
    check(o->rest_enabled() && o->feed_enabled(), "both step groups enabled");
    check(o->session_path == session_path && o->orders_path == orders_path, "paths read");
    check(o->config.get(key_rest_base_uri) == std::string{base_uri} &&
              o->config.get(key_dhan_feed_uri) == std::string{feed_uri},
          "URIs placed under their harness keys");
    check(o->feed_timeout == milliseconds{200}, "feed timeout read");
    check(o->feed_subscription &&
              *o->feed_subscription ==
                  DhanFeedSubscription{DhanFeedMode::TICKER, {{1, 101}, {2, 202}}},
          "feed subscription read");
    check(!check_drill_guard(*o), "guard satisfied");

    const auto rest_only = parse({"--execute-drill", "--auth-id=G1", "--rest-base-uri=https://api.example.com",
                                  "--session-path=/a", "--orders-path=/b", "--LT_HTTP_SEND_WINDOW_MS=500"});
    const auto* r = std::get_if<DrillOptions>(&rest_only);
    check(r != nullptr && r->rest_enabled() && !r->feed_enabled() &&
              r->config.get("LT_HTTP_SEND_WINDOW_MS") == std::string{"500"},
          "REST only, with a pass-through harness key");
    check(r != nullptr && r->feed_timeout == default_feed_timeout, "default feed timeout");
}

void test_arguments_refused()
{
    check(refused_with({"--bogus=1"}, DrillArgError::UNKNOWN_ARGUMENT, 0), "unknown flag");
    check(refused_with({"--execute-drill", "stray"}, DrillArgError::UNKNOWN_ARGUMENT, 1),
          "positional argument");
    check(refused_with({"--execute-drill=yes"}, DrillArgError::MALFORMED, 0, flag_execute_drill),
          "--execute-drill takes no value");
    check(refused_with({"--auth-id"}, DrillArgError::MALFORMED, 0, flag_auth_id),
          "flag without a value");
    check(refused_with({"--execute-drill", "--execute-drill"}, DrillArgError::DUPLICATE, 1),
          "repeated --execute-drill");
    check(refused_with({"--auth-id=A", "--auth-id=B"}, DrillArgError::DUPLICATE, 1, flag_auth_id),
          "repeated flag");
    check(refused_with({"--LT_X=1", "--LT_X=2"}, DrillArgError::DUPLICATE, 1),
          "repeated harness key");
    check(refused_with({"--LT_A-B=1"}, DrillArgError::MALFORMED, 0), "harness key not an identifier");
    check(refused_with({"--LT_X"}, DrillArgError::MALFORMED, 0), "harness key without a value");
    check(refused_with({"--LT_REST_BASE_URI=https://api.example.com"}, DrillArgError::UNKNOWN_ARGUMENT, 0),
          "REST URI only through its named flag");
    check(refused_with({"--LT_DHAN_FEED_URI=wss://stream.example.net"}, DrillArgError::UNKNOWN_ARGUMENT, 0),
          "feed URI only through its named flag");

    for (const std::string& id :
         std::vector<std::string>{"", "a b", "a/b", "a.b", std::string(65, 'a')}) {
        check(refused_with({"--auth-id=" + id}, DrillArgError::INVALID_VALUE, 0, flag_auth_id),
              "invalid auth id refused");
    }
    check(is_valid_auth_id(std::string(64, 'a')) && is_valid_auth_id("LIVE-TR-003_G0"),
          "auth id: 64 characters, letters, digits, '-' and '_'");

    // Scheme refusals: only https for REST and wss for the feed.
    for (const std::string uri : {"http://api.example.com/v1", "wss://api.example.com/v1",
                                  "ftp://api.example.com", "api.example.com/v1",
                                  "https://user@api.example.com/v1", "https://api.example.com/v1?x=1",
                                  "https://api.example.com/v1#f", "https:///v1"}) {
        check(refused_with({"--rest-base-uri=" + uri}, DrillArgError::INVALID_VALUE, 0, flag_rest_base_uri),
              "REST base URI refused: " + uri);
    }
    for (const std::string uri : {"ws://stream.example.net/feed", "https://stream.example.net/feed",
                                  "wss://user@stream.example.net/feed", "wss://stream.example.net/#f"}) {
        check(refused_with({"--feed-uri=" + uri}, DrillArgError::INVALID_VALUE, 0, flag_feed_uri),
              "feed URI refused: " + uri);
    }
    for (const std::string& path :
         std::vector<std::string>{"", "s/login", "/a?b=1", "/a#b", "/a b", "/a\tb",
                                  "/" + std::string(max_drill_path_size, 'a')}) {
        check(refused_with({"--session-path=" + path}, DrillArgError::INVALID_VALUE, 0, flag_session_path),
              "session path refused");
        check(refused_with({"--orders-path=" + path}, DrillArgError::INVALID_VALUE, 0, flag_orders_path),
              "orders path refused");
    }
    for (const std::string ms : {"99", "60001", "abc", "", "-5", "1e3"}) {
        check(refused_with({"--feed-timeout-ms=" + ms}, DrillArgError::INVALID_VALUE, 0, flag_feed_timeout_ms),
              "feed timeout out of range or not a number");
    }
    check(refused_with({"--feed-sub-payload=BOGUS:1:1"}, DrillArgError::INVALID_VALUE, 0,
                       flag_feed_sub_payload),
          "feed subscription refused");

    // Incomplete step groups and an empty command line.
    const std::vector<std::string> guard = {"--execute-drill", "--auth-id=G1"};
    auto with = [&guard](std::vector<std::string> extra) {
        std::vector<std::string> args = guard;
        args.insert(args.end(), extra.begin(), extra.end());
        return args;
    };
    check(refused_with(with({"--rest-base-uri=https://api.example.com", "--session-path=/a"}),
                       DrillArgError::INCOMPLETE, 4, flag_orders_path),
          "REST group without the orders path");
    check(refused_with(with({"--session-path=/a", "--orders-path=/b"}), DrillArgError::INCOMPLETE, 4,
                       flag_rest_base_uri),
          "REST group without the base URI");
    check(refused_with(with({"--feed-uri=wss://stream.example.net/f"}), DrillArgError::INCOMPLETE, 3,
                       flag_feed_sub_payload),
          "feed without a subscription");
    check(refused_with(with({"--feed-timeout-ms=500"}), DrillArgError::INCOMPLETE, 3, flag_feed_uri),
          "feed timeout without a feed");
    check(refused_with(guard, DrillArgError::NOTHING_TO_DO, 2), "no step requested");
    check(refused_with({}, DrillArgError::NOTHING_TO_DO, 0), "empty command line");
}

void test_feed_subscription()
{
    check(parse_feed_subscription("QUOTE:3:0") ==
              DhanFeedSubscription{DhanFeedMode::QUOTE, {{3, 0}}},
          "quote mode, security id 0");
    check(parse_feed_subscription("FULL:255:2147483647") ==
              DhanFeedSubscription{DhanFeedMode::FULL, {{255, 2147483647}}},
          "full mode, largest segment and id");
    std::string hundred = "TICKER:1:1";
    for (int i = 1; i < 100; ++i) {
        hundred += ",1:1";
    }
    const auto accepted = parse_feed_subscription(hundred);
    check(accepted && accepted->instruments.size() == 100, "100 instruments accepted");
    const std::string hundred_one = hundred + ",1:1";
    for (const std::string& bad :
         std::vector<std::string>{"", "TICKER", "TICKER:", "ticker:1:1", "BOGUS:1:1", "TICKER:256:1",
                                  "TICKER:1:2147483648", "TICKER:1:-1", "TICKER:1:1:2", "TICKER:1",
                                  "TICKER:1:1,", "TICKER: 1:1", hundred_one}) {
        check(!parse_feed_subscription(bad), "feed subscription refused");
    }
}

void test_guard()
{
    DrillOptions o;
    check(check_drill_guard(o) == DrillGuardRefusal::EXECUTE_FLAG_MISSING, "no flags: execute missing");
    o.auth_id = "G1";
    check(check_drill_guard(o) == DrillGuardRefusal::EXECUTE_FLAG_MISSING, "auth id alone is not enough");
    o.execute = true;
    o.auth_id.reset();
    check(check_drill_guard(o) == DrillGuardRefusal::AUTH_ID_MISSING, "execute alone is not enough");
    o.auth_id = "bad id";
    check(check_drill_guard(o) == DrillGuardRefusal::AUTH_ID_MISSING, "invalid auth id is missing");
    o.auth_id = "G1";
    check(!check_drill_guard(o), "both present: guard passes");
}

// ---------------------------------------------------------------------------
// Vocabulary and JSON
// ---------------------------------------------------------------------------

void test_vocabulary()
{
    const DrillRestVocabulary v = vocabulary();
    check(v.app_key_field == "fa" && v.secret_field == "fs" && v.auth_header == "X-Synth-Auth",
          "names loaded");
    check(v.static_fields == std::vector<std::pair<std::string, std::string>>{{"src", "WB"}},
          "static fields loaded");
    check(v.token_path == std::vector<std::string>{"result", "tok"} &&
              v.orders_array_path == std::vector<std::string>{"result"},
          "JSON paths loaded");

    for (const std::string_view key : {key_drill_session_app_key_field, key_drill_session_secret_field,
                                       key_drill_token_path, key_drill_auth_header,
                                       key_drill_orders_array_path}) {
        MapConfigSource source;
        set_drill_vocabulary(source);
        source.set(std::string{key}, "");
        const auto loaded = load_drill_rest_vocabulary(source);
        const auto* e = std::get_if<ConfigError>(&loaded);
        check(e != nullptr && e->kind == ConfigErrorKind::MISSING && e->key == key,
              "missing key named: " + std::string{key});
    }

    const auto invalid = [](std::string_view key, std::string value) {
        MapConfigSource source;
        set_drill_vocabulary(source);
        source.set(std::string{key}, std::move(value));
        const auto loaded = load_drill_rest_vocabulary(source);
        const auto* e = std::get_if<ConfigError>(&loaded);
        return e != nullptr && e->kind == ConfigErrorKind::INVALID_VALUE && e->key == key;
    };
    check(invalid(key_drill_session_app_key_field, "a-b"), "field name not an identifier");
    check(invalid(key_drill_session_secret_field, "fa"), "both credential fields the same");
    check(invalid(key_drill_session_static_fields, ""), "empty static fields");
    check(invalid(key_drill_session_static_fields, "src"), "static field without a value");
    check(invalid(key_drill_session_static_fields, "src:a:b"), "static field with two values");
    check(invalid(key_drill_session_static_fields, "src:A,src:B"), "duplicate static field");
    check(invalid(key_drill_session_static_fields, "fa:A"), "static field reusing a credential field");
    check(invalid(key_drill_session_static_fields, "src:a b"), "static value not an identifier");
    check(invalid(key_drill_token_path, "$"), "token cannot be the root");
    check(invalid(key_drill_token_path, "a..b"), "empty path segment");
    check(invalid(key_drill_token_path, "a.b.c.d.e.f.g.h.i"), "path too long");
    check(invalid(key_drill_auth_header, "X Auth"), "header name not a token");

    MapConfigSource root;
    set_drill_vocabulary(root);
    root.set(std::string{key_drill_orders_array_path}, "$");
    const auto at_root = load_drill_rest_vocabulary(root);
    check(std::holds_alternative<DrillRestVocabulary>(at_root) &&
              std::get<DrillRestVocabulary>(at_root).orders_array_path.empty(),
          "order array at the root");

    MapConfigSource no_static;
    set_drill_vocabulary(no_static);
    MapConfigSource without;
    for (const std::string_view key : {key_drill_session_app_key_field, key_drill_session_secret_field,
                                       key_drill_token_path, key_drill_auth_header,
                                       key_drill_orders_array_path}) {
        without.set(std::string{key}, *no_static.get(key));
    }
    const auto plain = load_drill_rest_vocabulary(without);
    check(std::holds_alternative<DrillRestVocabulary>(plain) &&
              std::get<DrillRestVocabulary>(plain).static_fields.empty(),
          "static fields are optional");
}

std::variant<std::size_t, JsonPathError> length_at(std::string_view body, std::vector<std::string> path)
{
    return json_array_length(body, path);
}

bool length_is(std::string_view body, std::vector<std::string> path, std::size_t n)
{
    const auto r = length_at(body, std::move(path));
    return std::holds_alternative<std::size_t>(r) && std::get<std::size_t>(r) == n;
}

bool length_error(std::string_view body, std::vector<std::string> path, JsonPathError e)
{
    const auto r = length_at(body, std::move(path));
    return std::holds_alternative<JsonPathError>(r) && std::get<JsonPathError>(r) == e;
}

void test_json_paths()
{
    check(length_is("[]", {}, 0), "empty root array");
    check(length_is(R"( [1, "x", {"a":[1,2]}, [], null, true, false, -0.5e+3] )", {}, 8),
          "root array with every value type");
    check(length_is(R"({"result":[{"k":1},{"k":2},{"k":3}],"type":"ok"})", {"result"}, 3),
          "nested array counted, not its members");
    check(length_is(R"({"a":{"b":{"c":[[1],[2]]}}})", {"a", "b", "c"}, 2), "three-level path");
    check(length_is(R"({"r":[],"x":"\u00e9\ud83d\ude00\n"})", {"r"}, 0), "escapes elsewhere");
    check(length_is("{\"r\":[],\"x\":\"\xc3\xa9\xf0\x9f\x98\x80\"}", {"r"}, 0), "UTF-8 elsewhere");

    check(length_error(R"({"r":{}})", {"r"}, JsonPathError::WRONG_TYPE), "object is not an array");
    check(length_error(R"({"r":"[]"})", {"r"}, JsonPathError::WRONG_TYPE), "string is not an array");
    check(length_error(R"({"x":[]})", {"r"}, JsonPathError::NOT_FOUND), "missing member");
    check(length_error(R"([{"r":[]}])", {"r"}, JsonPathError::NOT_FOUND),
          "a path never goes through an array");

    const std::vector<std::string> malformed = {
        "",          "[",           "[1,]",        "{\"r\":[]} x",   "{\"r\":[],\"r\":[]}",
        "{r:[]}",    "[01]",        "[1.]",        "[.5]",           "[+1]",
        "[1e]",      "[tru]",       "[\"a]",       "[\"\\x\"]",      "[\"\\u12\"]",
        "[\"\\udc00\"]", "[\"\\ud800\"]", "[\"\\ud800\\u0041\"]", "[\"\x01\"]",
        "[\"\xc0\xaf\"]", "[\"\xed\xa0\x80\"]", "[\"\xf4\x90\x80\x80\"]", "[\"\xe2\x82\"]",
        "{\"r\":[] ,}", "[] []",     "{\"a\" 1}",    "nul"};
    for (const std::string& body : malformed) {
        check(length_error(body, {"r"}, JsonPathError::MALFORMED) ||
                  length_error(body, {}, JsonPathError::MALFORMED),
              "malformed JSON refused");
    }

    std::string deep;
    for (int i = 0; i < 16; ++i) {
        deep += "[";
    }
    std::string closing(16, ']');
    check(length_is(deep + closing, {}, 1), "16 levels accepted");
    check(length_error("[" + deep + closing + "]", {}, JsonPathError::TOO_DEEP), "17 levels refused");
    check(length_error(std::string(max_response_body_bytes + 1, ' '), {}, JsonPathError::TOO_LARGE),
          "body above the response ceiling refused");

    // Credential capture.
    const std::vector<std::string> path = {"result", "tok"};
    {
        auto r = json_take_credential(R"({"type":"x","result":{"tok":"TOK\u0041\/\"Z"}})", path);
        check(std::holds_alternative<Credential>(r) &&
                  CredentialTestPeer::view(std::get<Credential>(r)) == R"(TOKA/"Z)",
              "token decoded from its escapes");
    }
    {
        auto r = json_take_credential(R"({"result":{"tok":"a b"}})", path);
        check(std::holds_alternative<JsonPathError>(r) &&
                  std::get<JsonPathError>(r) == JsonPathError::VALUE_INVALID,
              "token with a space is not a credential");
    }
    {
        auto r = json_take_credential(R"({"result":{"tok":""}})", path);
        check(std::holds_alternative<JsonPathError>(r) &&
                  std::get<JsonPathError>(r) == JsonPathError::VALUE_INVALID,
              "empty token refused");
    }
    {
        auto r = json_take_credential(R"({"result":{"tok":"\u00e9"}})", path);
        check(std::holds_alternative<JsonPathError>(r) &&
                  std::get<JsonPathError>(r) == JsonPathError::VALUE_INVALID,
              "non-ASCII token refused");
    }
    {
        auto r = json_take_credential(R"({"result":{"tok":12}})", path);
        check(std::holds_alternative<JsonPathError>(r) &&
                  std::get<JsonPathError>(r) == JsonPathError::WRONG_TYPE,
              "numeric token refused");
    }
    {
        auto r = json_take_credential(R"({"result":{"tok":"ABC"}} trailing)", path);
        check(std::holds_alternative<JsonPathError>(r) &&
                  std::get<JsonPathError>(r) == JsonPathError::MALFORMED,
              "token in a malformed document refused");
    }
}

// ---------------------------------------------------------------------------
// Drill steps
// ---------------------------------------------------------------------------

DrillPlan full_plan(milliseconds feed_timeout = milliseconds{200})
{
    DrillPlan plan;
    plan.rest = DrillRestPlan{std::string{base_uri} + std::string{session_path},
                              std::string{base_uri} + std::string{orders_path}, vocabulary()};
    plan.feed = DrillFeedPlan{DhanFeedSubscription{DhanFeedMode::TICKER, {{1, 101}}}, feed_timeout};
    return plan;
}

constexpr std::string_view session_ok = R"({"type":"success","result":{"tok":"TOKSYN9","uid":"U1"}})";
constexpr std::string_view orders_ok =
    R"({"type":"success","result":[{"OrderStatus":"New","AppOrderID":71},{"OrderStatus":"Filled"}]})";

void test_session_body()
{
    const auto body = HandshakeDrill::compose_session_body(vocabulary(), rest_credentials());
    check(body && body->view() == R"({"fa":"SYNAPPK1","fs":"q\"b\\c","src":"WB"})",
          "session body from the injected names, credentials JSON-escaped");
}

void test_drill_pass()
{
    FakeClock clock;
    FakeRest rest{clock};
    FakeFeed feed;
    rest.respond(200, std::string{session_ok});
    rest.respond(200, std::string{orders_ok});
    feed.push(DhanFeedFrameKind::CONNECTED);
    feed.push(DhanFeedFrameKind::PACKET, {1, 2, 3});
    feed.push(DhanFeedFrameKind::HEARTBEAT);
    feed.push(DhanFeedFrameKind::PACKET, {4});
    const DrillRestCredentials creds = rest_credentials();

    const DrillReport report = HandshakeDrill::run(full_plan(), &rest, &creds, &feed, clock);
    check(report.passed() && report.steps.size() == 3, "all three steps pass");
    if (report.steps.size() != 3) {
        return;
    }
    const DrillStepReport& s = report.steps[0];
    check(s.step == DrillStep::REST_SESSION && s.result == DrillStepResult::PASS && !s.error &&
              s.http_status == 200 && s.latency == milliseconds{25},
          "session: status and latency");
    const DrillStepReport& o = report.steps[1];
    check(o.step == DrillStep::REST_ORDERS && o.result == DrillStepResult::PASS &&
              o.http_status == 200 && o.order_count == 2u && o.latency == milliseconds{25},
          "orders: status, latency, and the order count only");
    const DrillStepReport& f = report.steps[2];
    check(f.step == DrillStep::FEED && f.result == DrillStepResult::PASS &&
              f.feed == DrillFeedCounts{1, 2, 1, 1} && f.latency == milliseconds{200},
          "feed: frame counts over the whole window, then a clean close");
    check(feed.opens == 1 && feed.closes == 1 &&
              feed.opened_with == DhanFeedSubscription{DhanFeedMode::TICKER, {{1, 101}}},
          "feed opened once with the plan's subscription and closed once");

    check(rest.requests.size() == 2, "exactly two REST requests");
    if (rest.requests.size() == 2) {
        const HttpRequest& login = rest.requests[0];
        check(login.method == HttpMethod::POST && login.operation == drill_operation_session &&
                  login.target == "https://api.example.com/v1/s/login",
              "session: POST to base + injected path");
        check(login.headers == std::vector<HttpHeader>{{"Content-Type", "application/json"}},
              "session: JSON content type only");
        check(login.body == R"({"fa":"SYNAPPK1","fs":"q\"b\\c","src":"WB"})", "session: body sent");
        const HttpRequest& book = rest.requests[1];
        check(book.method == HttpMethod::GET && book.operation == drill_operation_orders &&
                  book.target == "https://api.example.com/v1/s/book" && book.body.empty(),
              "orders: GET to base + injected path, no body");
        check(book.headers == std::vector<HttpHeader>{{"X-Synth-Auth", std::string{session_value}}},
              "orders: the session token in the injected header");
    }
}

void test_drill_rest_failures()
{
    const auto run_rest = [](FakeRest& rest, FakeClock& clock) {
        DrillPlan plan = full_plan();
        plan.feed.reset();
        const DrillRestCredentials creds = rest_credentials();
        return HandshakeDrill::run(plan, &rest, &creds, nullptr, clock);
    };
    const auto session_fails = [](const DrillReport& r, DrillError e) {
        return r.steps.size() == 2 && r.steps[0].result == DrillStepResult::FAIL &&
               r.steps[0].error == e && r.steps[1].result == DrillStepResult::SKIPPED &&
               r.steps[1].error == DrillError::PREREQUISITE_FAILED && !r.passed();
    };

    {
        FakeClock clock;
        FakeRest rest{clock};
        rest.latency = milliseconds{500};
        rest.fail(TransportFailure::OUTCOME_UNKNOWN);
        const DrillReport r = run_rest(rest, clock);
        check(session_fails(r, DrillError::TRANSPORT_OUTCOME_UNKNOWN) &&
                  r.steps[0].latency == milliseconds{500} && !r.steps[0].http_status,
              "session timeout: OUTCOME_UNKNOWN, latency kept, orders skipped");
        check(rest.requests.size() == 1, "no order query after a failed session");
    }
    {
        FakeClock clock;
        FakeRest rest{clock};
        rest.fail(TransportFailure::NOT_SENT);
        check(session_fails(run_rest(rest, clock), DrillError::TRANSPORT_NOT_SENT),
              "session NOT_SENT");
    }
    struct Case {
        std::uint16_t status;
        std::string body;
        DrillError error;
    };
    const std::vector<Case> cases = {
        {401, R"({"type":"error"})", DrillError::HTTP_STATUS_UNEXPECTED},
        {201, std::string{session_ok}, DrillError::HTTP_STATUS_UNEXPECTED},
        {200, "not json", DrillError::BODY_MALFORMED},
        {200, R"({"result":{}})", DrillError::FIELD_MISSING},
        {200, R"({"result":{"tok":7}})", DrillError::FIELD_TYPE_MISMATCH},
        {200, R"({"result":{"tok":"a b"}})", DrillError::FIELD_VALUE_INVALID},
    };
    for (const Case& c : cases) {
        FakeClock clock;
        FakeRest rest{clock};
        rest.respond(c.status, c.body);
        const DrillReport r = run_rest(rest, clock);
        check(session_fails(r, c.error) && r.steps[0].http_status == c.status,
              "session failure: " + std::string{to_string(c.error)});
    }
    {
        FakeClock clock;
        FakeRest rest{clock};
        rest.respond(200, std::string{session_ok});
        rest.respond(200, R"({"result":{"orders":[]}})");
        const DrillReport r = run_rest(rest, clock);
        check(r.steps.size() == 2 && r.steps[0].result == DrillStepResult::PASS &&
                  r.steps[1].result == DrillStepResult::FAIL &&
                  r.steps[1].error == DrillError::FIELD_TYPE_MISMATCH && !r.steps[1].order_count,
              "order array missing at the path: FAIL, no count");
    }
    {
        FakeClock clock;
        FakeRest rest{clock};
        rest.respond(200, std::string{session_ok});
        rest.fail(TransportFailure::OUTCOME_UNKNOWN);
        const DrillReport r = run_rest(rest, clock);
        check(r.steps.size() == 2 && r.steps[1].result == DrillStepResult::FAIL &&
                  r.steps[1].error == DrillError::TRANSPORT_OUTCOME_UNKNOWN,
              "order query timeout: OUTCOME_UNKNOWN");
    }
    {
        FakeClock clock;
        DrillPlan plan = full_plan();
        plan.feed.reset();
        const DrillReport r = HandshakeDrill::run(plan, nullptr, nullptr, nullptr, clock);
        check(session_fails(r, DrillError::PREREQUISITE_FAILED), "no REST port: prerequisite failed");
    }
}

void test_drill_feed_failures()
{
    DrillPlan plan = full_plan(milliseconds{300});
    plan.rest.reset();
    {
        FakeClock clock;
        FakeFeed feed;
        feed.open_status = DhanFeedOpenStatus::NOT_STARTED;
        const DrillReport r = HandshakeDrill::run(plan, nullptr, nullptr, &feed, clock);
        check(r.steps.size() == 1 && r.steps[0].result == DrillStepResult::FAIL &&
                  r.steps[0].error == DrillError::FEED_NOT_STARTED && feed.polls == 0,
              "feed refused to start: FAIL, nothing polled");
    }
    {
        // Nothing ever arrives: the drill waits out the window, closes, and
        // reports the feed as not connected.
        FakeClock clock;
        FakeFeed feed;
        const DrillReport r = HandshakeDrill::run(plan, nullptr, nullptr, &feed, clock);
        check(r.steps.size() == 1 && r.steps[0].result == DrillStepResult::FAIL &&
                  r.steps[0].error == DrillError::FEED_NOT_CONNECTED &&
                  r.steps[0].latency == milliseconds{300} &&
                  r.steps[0].feed == DrillFeedCounts{0, 0, 0, 1},
              "feed timeout: FEED_NOT_CONNECTED after the whole window");
        check(clock.slept() == milliseconds{300} && feed.closes == 1,
              "the window is slept in bounded steps, then the feed is closed");
    }
    {
        // Connected, then dropped: still a handshake, with the drop counted.
        FakeClock clock;
        FakeFeed feed;
        feed.push(DhanFeedFrameKind::CONNECTED);
        feed.push(DhanFeedFrameKind::DISCONNECTED);
        const DrillReport r = HandshakeDrill::run(plan, nullptr, nullptr, &feed, clock);
        check(r.passed() && r.steps[0].feed == DrillFeedCounts{1, 0, 0, 2},
              "connected then dropped: PASS with both disconnects counted");
    }
    {
        FakeClock clock;
        const DrillReport r = HandshakeDrill::run(plan, nullptr, nullptr, nullptr, clock);
        check(r.steps.size() == 1 && r.steps[0].error == DrillError::PREREQUISITE_FAILED && !r.passed(),
              "no feed port: prerequisite failed");
    }
    {
        FakeClock clock;
        const DrillReport r = HandshakeDrill::run(DrillPlan{}, nullptr, nullptr, nullptr, clock);
        check(r.steps.empty() && !r.passed(), "an empty plan does not pass");
    }
}

void test_report_rendering()
{
    const DrillStepReport s{DrillStep::REST_SESSION, DrillStepResult::FAIL,
                            DrillError::HTTP_STATUS_UNEXPECTED, std::uint16_t{401}, milliseconds{12},
                            {}, {}};
    check(s.render() == "drill step=REST_SESSION result=FAIL error=HTTP_STATUS_UNEXPECTED error_code=3 "
                        "http_status=401 latency_ms=12",
          "step line: fixed fields and order");
    const DrillStepReport f{DrillStep::FEED, DrillStepResult::PASS, {}, {}, milliseconds{5000}, {},
                            DrillFeedCounts{1, 9, 0, 1}};
    check(f.render() ==
              "drill step=FEED result=PASS window_ms=5000 connected=1 packets=9 heartbeats=0 disconnects=1",
          "feed line");
    const DrillStepReport o{DrillStep::REST_ORDERS, DrillStepResult::PASS, {}, std::uint16_t{200},
                            milliseconds{3}, 4u, {}};
    check(o.render() == "drill step=REST_ORDERS result=PASS http_status=200 latency_ms=3 order_count=4",
          "orders line");
    DrillReport report;
    report.steps = {s, o, f};
    check(report.render_summary() == "drill summary=FAIL steps=3 failed=1 skipped=0", "summary line");
}

// ---------------------------------------------------------------------------
// Command-line driver
// ---------------------------------------------------------------------------

void test_cli_guard()
{
    std::vector<std::string> no_execute = full_args();
    no_execute.erase(no_execute.begin());
    std::vector<std::string> no_auth = full_args();
    no_auth.erase(no_auth.begin() + 1);
    for (const auto& [args, refusal] :
         {std::pair{no_execute, std::string{"guard=EXECUTE_FLAG_MISSING"}},
          std::pair{no_auth, std::string{"guard=AUTH_ID_MISSING"}},
          std::pair{std::vector<std::string>{}, std::string{"argument_error=NOTHING_TO_DO"}}}) {
        FakeEnvironment env;
        check(run_cli(env, args) == drill_exit_refused, "guard refusal: exit code 2");
        check(env.touches() == 0 && env.rest.requests.empty() && env.feed.opens == 0,
              "guard refusal: no credential read, no transport created, nothing sent");
        check(env.out_lines.empty() && env.err_lines.size() == 2 &&
                  env.err_lines[0] == "drill refused: " + refusal &&
                  env.err_lines[1] == drill_usage(),
              "guard refusal: reason and usage on stderr, nothing on stdout");
    }
}

void test_cli_refusals()
{
    {
        FakeEnvironment env;
        std::vector<std::string> args = full_args();
        args.emplace_back("--bogus=VALUE_SHOULD_NOT_ECHO");
        check(run_cli(env, args) == drill_exit_refused && env.touches() == 0,
              "unknown argument refused before anything is touched");
        check(!env.err_lines.empty() &&
                  env.err_lines[0] == "drill refused: argument_error=UNKNOWN_ARGUMENT argument=9" &&
                  !contains(env.all_output(), "VALUE_SHOULD_NOT_ECHO"),
              "refusal names the argument position, never its text");
    }
    {
        FakeEnvironment env;
        std::vector<std::string> args = full_args();
        args[2] = "--rest-base-uri=http://api.example.com/v1";
        check(run_cli(env, args) == drill_exit_refused && env.touches() == 0 &&
                  env.err_lines[0] ==
                      "drill refused: argument_error=INVALID_VALUE argument=3 flag=--rest-base-uri",
              "plain http refused by the driver");
    }
    {
        FakeEnvironment env;
        env.config = MapConfigSource{};
        check(run_cli(env, full_args()) == drill_exit_setup_failed && env.touches() == 0,
              "missing configuration: exit 3 before any credential read");
        check(env.err_lines.size() == 1 &&
                  env.err_lines[0] == "drill refused: config_error=MISSING key=LT_HTTP_SEND_WINDOW_MS",
              "missing configuration names the key");
    }
    {
        FakeEnvironment env;
        std::vector<std::string> args = full_args();
        args[6] = "--feed-sub-payload=TICKER:9:1";  // Segment 9 is not in the vocabulary.
        check(run_cli(env, args) == drill_exit_setup_failed && env.touches() == 0 &&
                  env.err_lines[0] == "drill refused: config_error=INVALID_VALUE key=--feed-sub-payload",
              "subscription the vocabulary cannot encode: exit 3");
    }
    {
        FakeEnvironment env;
        env.rest_credential_failure = DrillCredentialFailure{DrillCredentialError::MISSING,
                                                             drill_credential_names.rest_app_key};
        check(run_cli(env, full_args()) == drill_exit_setup_failed &&
                  env.rest_transports == 0 && env.feed_transports == 0,
              "missing credential: exit 3, no transport created");
        check(env.err_lines[0] ==
                  "drill refused: credential_error=MISSING variable=DRILL_REST_APP_KEY",
              "credential refusal names the variable only");
    }
    {
        FakeEnvironment env;
        env.rest_startup_failure = StartupError{StartupErrorKind::SESSION_FAILED, 87};
        check(run_cli(env, full_args()) == drill_exit_setup_failed && env.feed_transports == 0 &&
                  env.rest.requests.empty(),
              "transport start-up failure: exit 3, nothing sent");
        check(env.err_lines[0] ==
                  "drill refused: startup_error=SESSION_FAILED transport=REST os_error=87",
              "start-up refusal: kind and numeric OS code");
    }
}

void test_cli_run_and_redaction()
{
    {
        FakeEnvironment env;
        env.rest.respond(200, std::string{session_ok});
        env.rest.respond(200, std::string{orders_ok});
        env.feed.push(DhanFeedFrameKind::CONNECTED);
        env.feed.push(DhanFeedFrameKind::PACKET, {0x41, 0x42});
        check(run_cli(env, full_args()) == drill_exit_pass, "full drill: exit 0");
        check(env.rest_credential_reads == 1 && env.feed_credential_reads == 1 &&
                  env.rest_transports == 1 && env.feed_transports == 1,
              "credentials read once, each transport created once");
        check(env.out_lines ==
                  std::vector<std::string>{
                      "drill step=REST_SESSION result=PASS http_status=200 latency_ms=25",
                      "drill step=REST_ORDERS result=PASS http_status=200 latency_ms=25 order_count=2",
                      "drill step=FEED result=PASS window_ms=200 connected=1 packets=1 heartbeats=0 "
                      "disconnects=1",
                      "drill summary=PASS steps=3 failed=0 skipped=0"},
              "report lines");
        check(env.err_lines.empty(), "nothing on stderr");

        // H10: nothing outside the allow-list reaches either stream.
        const std::string all = env.all_output();
        for (const std::string_view forbidden :
             {cred_a, std::string_view{"q\"b"}, session_value, feed_client, feed_value, gate_id,
              std::string_view{"example"}, session_path, orders_path, std::string_view{"OrderStatus"},
              std::string_view{"AppOrderID"}, std::string_view{"New"}, std::string_view{"uid"},
              std::string_view{"X-Synth-Auth"}, std::string_view{"tok"}, std::string_view{"AB"}}) {
            check(!contains(all, forbidden), "not printed: " + std::string{forbidden});
        }
    }
    {
        FakeEnvironment env;
        env.rest.respond(403, R"({"type":"error","description":"TOKSYN9 denied"})");
        check(run_cli(env, full_args()) == drill_exit_step_failed, "a failed step: exit 1");
        check(env.out_lines.size() == 4 &&
                  env.out_lines[0] ==
                      "drill step=REST_SESSION result=FAIL error=HTTP_STATUS_UNEXPECTED error_code=3 "
                      "http_status=403 latency_ms=25" &&
                  env.out_lines[1] ==
                      "drill step=REST_ORDERS result=SKIPPED error=PREREQUISITE_FAILED error_code=10" &&
                  env.out_lines[2].starts_with("drill step=FEED result=FAIL error=FEED_NOT_CONNECTED") &&
                  env.out_lines[3] == "drill summary=FAIL steps=3 failed=2 skipped=1",
              "failure lines");
        check(!contains(env.all_output(), "TOKSYN9") && !contains(env.all_output(), "denied"),
              "an error body is never printed");
    }
}

// ---------------------------------------------------------------------------
// Credentials from the environment (synthetic variable names only)
// ---------------------------------------------------------------------------

constexpr DrillCredentialNames synthetic_names{"LT_TEST_DRILL_CRED_A", "LT_TEST_DRILL_CRED_B",
                                               "LT_TEST_DRILL_CRED_C", "LT_TEST_DRILL_CRED_D"};

void test_environment_credentials()
{
    check(_putenv_s("LT_TEST_DRILL_CRED_A", "synthetic-a-01") == 0 &&
              _putenv_s("LT_TEST_DRILL_CRED_B", "synthetic-b-02") == 0,
          "set synthetic REST variables");
    auto rest = take_drill_rest_credentials(synthetic_names);
    check(std::holds_alternative<DrillRestCredentials>(rest), "REST pair read");
    if (auto* c = std::get_if<DrillRestCredentials>(&rest)) {
        check(CredentialTestPeer::view(c->app_key) == "synthetic-a-01" &&
                  CredentialTestPeer::view(c->secret_key) == "synthetic-b-02",
              "REST pair values");
    }
    check(!environment_has("LT_TEST_DRILL_CRED_A") && !environment_has("LT_TEST_DRILL_CRED_B"),
          "both REST variables scrubbed");

    // The second is missing: the first is still read and removed.
    check(_putenv_s("LT_TEST_DRILL_CRED_D", "synthetic-d-04") == 0, "set one feed variable");
    auto feed = take_drill_feed_credentials(synthetic_names);
    const auto* f = std::get_if<DrillCredentialFailure>(&feed);
    check(f != nullptr && f->kind == DrillCredentialError::MISSING &&
              f->variable == "LT_TEST_DRILL_CRED_C",
          "missing feed variable named");
    check(!environment_has("LT_TEST_DRILL_CRED_D"), "the present variable is scrubbed anyway");

    check(_putenv_s("LT_TEST_DRILL_CRED_C", "synthetic-c-03") == 0 &&
              _putenv_s("LT_TEST_DRILL_CRED_D", "has space") == 0,
          "set feed variables, one invalid");
    auto invalid = take_drill_feed_credentials(synthetic_names);
    const auto* i = std::get_if<DrillCredentialFailure>(&invalid);
    check(i != nullptr && i->kind == DrillCredentialError::INVALID &&
              i->variable == "LT_TEST_DRILL_CRED_D" && !environment_has("LT_TEST_DRILL_CRED_C") &&
              !environment_has("LT_TEST_DRILL_CRED_D"),
          "invalid feed variable named, both scrubbed");
}

}  // namespace

int main()
{
    test_arguments_accepted();
    test_arguments_refused();
    test_feed_subscription();
    test_guard();
    test_vocabulary();
    test_json_paths();
    test_session_body();
    test_drill_pass();
    test_drill_rest_failures();
    test_drill_feed_failures();
    test_report_rendering();
    test_cli_guard();
    test_cli_refusals();
    test_cli_run_and_redaction();
    test_environment_credentials();
    return lt_test::finish("test_handshake_drill");
}
