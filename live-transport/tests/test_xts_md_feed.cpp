// The read-only XTS market-data feed session at its offline boundaries
// (LIVE-TR-008; ADR-0005 H4-H10):
// - command-line parsing, scheme and path refusals, and the guard;
// - the injected vocabulary;
// - the request bodies and the stream subscription;
// - the six steps against in-memory ports on a fake clock, including every
//   failure path and the clean-up it guarantees (unsubscribe what was
//   subscribed, log out after a login);
// - the command-line driver: a refused guard or configuration reads no
//   credential and creates no transport, and nothing outside the H10
//   allow-list is printed.
// No socket is opened and no request reaches a network stack. Hosts are RFC
// 2606 reserved names; every credential, name, and value is synthetic. No
// test reads the real credential variables.

#include "test_support.hpp"

#include <live_transport/xts_md_feed.hpp>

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
constexpr std::string_view base_uri = "https://md.example.com/synthmd";
constexpr std::string_view socket_uri = "wss://md.example.com/synthmd/sio";
constexpr std::string_view gate_id = "GATE-XMD-SYNTH";
constexpr std::string_view cred_a = "SYNMDAPP1";
constexpr std::string_view cred_b = R"(s"q\2)";
constexpr std::string_view token_value = "MDTOKSYN7";
constexpr std::string_view user_value = "MDUSRSYN3";
constexpr std::string_view login_ok = R"({"type":"success","result":{"tk":"MDTOKSYN7","uid":"MDUSRSYN3"}})";

std::vector<std::string_view> view_of(const std::vector<std::string>& args)
{
    return {args.begin(), args.end()};
}

std::vector<std::string> full_args()
{
    return {"--execute-feed",
            "--auth-id=" + std::string{gate_id},
            "--rest-base-uri=" + std::string{base_uri},
            "--login-path=/a/in",
            "--subscription-path=/i/sub",
            "--logout-path=/a/out",
            "--socket-uri=" + std::string{socket_uri},
            "--instruments=2:35001,1:26000",
            "--codes=1501,1502",
            "--duration-ms=2000",
            "--connect-timeout-ms=500"};
}

std::variant<XtsMdOptions, DrillArgFailure> parse(const std::vector<std::string>& args)
{
    const std::vector<std::string_view> views = view_of(args);
    return parse_xts_md_arguments(views);
}

bool refused_with(const std::vector<std::string>& args, DrillArgError kind,
                  std::string_view flag = {})
{
    const auto result = parse(args);
    const auto* f = std::get_if<DrillArgFailure>(&result);
    return f != nullptr && f->kind == kind && (flag.empty() || f->flag == flag);
}

std::vector<std::string> without(std::vector<std::string> args, std::string_view prefix)
{
    std::erase_if(args, [&](const std::string& a) { return a.starts_with(prefix); });
    return args;
}

std::vector<std::string> with(std::vector<std::string> args, std::string_view prefix,
                              std::string value)
{
    for (std::string& a : args) {
        if (a.starts_with(prefix)) {
            a = std::move(value);
            return args;
        }
    }
    args.push_back(std::move(value));
    return args;
}

void set_vocabulary(MapConfigSource& source)
{
    source.set(std::string{key_xmd_app_key_field}, "fa");
    source.set(std::string{key_xmd_secret_field}, "fs");
    source.set(std::string{key_xmd_session_static_fields}, "src:WB");
    source.set(std::string{key_xmd_token_path}, "result.tk");
    source.set(std::string{key_xmd_user_path}, "result.uid");
    source.set(std::string{key_xmd_auth_header}, "X-Synth-Auth");
    source.set(std::string{key_xmd_instruments_field}, "ins");
    source.set(std::string{key_xmd_segment_field}, "seg");
    source.set(std::string{key_xmd_instrument_field}, "iid");
    source.set(std::string{key_xmd_code_field}, "mc");
    source.set(std::string{key_xmd_socket_token_param}, "tkp");
    source.set(std::string{key_xmd_socket_user_param}, "uidp");
    source.set(std::string{key_xmd_socket_static_params}, "fmt:Bin,mode:Full");
    source.set(std::string{key_xmd_namespace}, "/");
    source.set(std::string{key_xmd_events}, "1105,bin-ev");
    source.set(std::string{key_xmd_engine_io}, "3");
}

MapConfigSource full_environment()
{
    MapConfigSource source;
    lt_test::set_recommended_limits(source);
    set_vocabulary(source);
    return source;
}

XtsMdVocabulary vocabulary()
{
    MapConfigSource source;
    set_vocabulary(source);
    return std::get<XtsMdVocabulary>(load_xts_md_vocabulary(source));
}

DrillRestCredentials credentials()
{
    return DrillRestCredentials{std::move(*Credential::create(std::string{cred_a})),
                                std::move(*Credential::create(std::string{cred_b}))};
}

XtsMdPlan plan()
{
    return XtsMdPlan{std::string{base_uri} + "/a/in",
                     std::string{base_uri} + "/i/sub",
                     std::string{base_uri} + "/a/out",
                     vocabulary(),
                     {XtsMdInstrument{2, 35001}, XtsMdInstrument{1, 26000}},
                     {1501, 1502},
                     milliseconds{2000},
                     milliseconds{500}};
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
        clock_.advance(milliseconds{20});
        if (results.empty()) {
            return TransportFailure::OUTCOME_UNKNOWN;
        }
        HttpResult r = results.front();
        results.pop_front();
        return r;
    }

    void respond(std::uint16_t status, std::string body = R"({"type":"success"})")
    {
        results.emplace_back(HttpResponse{status, {}, std::move(body)});
    }
    void fail(TransportFailure failure) { results.emplace_back(failure); }

    std::deque<HttpResult> results;
    std::vector<HttpRequest> requests;

  private:
    FakeClock& clock_;
};

// Frames become pollable once the fake clock reaches their time.
class FakeStream final : public SocketIoTransportPort {
  public:
    explicit FakeStream(FakeClock& clock) : clock_{clock} {}

    SocketIoOpenStatus open(const SocketIoSubscription& subscription) noexcept override
    {
        ++opens;
        opened_with = subscription;
        opened_at = clock_.now();
        return open_status;
    }
    std::optional<SocketIoFrame> poll() noexcept override
    {
        if (opens == 0 || frames.empty() || clock_.now() < opened_at + frames.front().first) {
            return std::nullopt;
        }
        SocketIoFrame f = frames.front().second;
        frames.pop_front();
        return f;
    }
    void close() noexcept override
    {
        ++closes;
        frames.clear();
        frames.emplace_back(milliseconds{0}, SocketIoFrame{SocketIoFrameKind::DISCONNECTED, {}, {}, {}});
    }

    void push(milliseconds at, SocketIoFrameKind kind, std::string name = {},
              std::vector<std::vector<std::uint8_t>> attachments = {})
    {
        frames.emplace_back(at, SocketIoFrame{kind, std::move(name), {}, std::move(attachments)});
    }

    // CONNECTED at 50 ms, two binary events, one text event, a heartbeat.
    void script_feed()
    {
        push(milliseconds{50}, SocketIoFrameKind::CONNECTED);
        push(milliseconds{600}, SocketIoFrameKind::EVENT, "1105", {{1, 2, 3}});
        push(milliseconds{700}, SocketIoFrameKind::EVENT, "bin-ev", {{4}, {5, 6}});
        push(milliseconds{800}, SocketIoFrameKind::EVENT, "1105");
        push(milliseconds{900}, SocketIoFrameKind::HEARTBEAT);
    }

    SocketIoOpenStatus open_status{SocketIoOpenStatus::STARTED};
    std::deque<std::pair<milliseconds, SocketIoFrame>> frames;
    std::optional<SocketIoSubscription> opened_with;
    std::chrono::steady_clock::time_point opened_at{};
    int opens{0};
    int closes{0};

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

class StreamProxy final : public SocketIoTransportPort {
  public:
    explicit StreamProxy(FakeStream& target) : target_{target} {}
    SocketIoOpenStatus open(const SocketIoSubscription& s) noexcept override { return target_.open(s); }
    std::optional<SocketIoFrame> poll() noexcept override { return target_.poll(); }
    void close() noexcept override { target_.close(); }

  private:
    FakeStream& target_;
};

class FakeEnvironment final : public XtsMdEnvironment {
  public:
    FakeEnvironment() : rest{fake_clock}, stream{fake_clock} {}

    const ConfigSource& configuration() noexcept override { return config; }

    std::variant<DrillRestCredentials, DrillCredentialFailure> take_credentials() noexcept override
    {
        ++credential_reads;
        if (credential_failure) {
            return *credential_failure;
        }
        return credentials();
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

    std::variant<std::unique_ptr<SocketIoTransportPort>, StartupError>
    make_stream_transport(const StreamConfig& config_in, SocketIoOptions options) noexcept override
    {
        ++stream_transports;
        stream_options = options;
        stream_config = config_in;
        return std::unique_ptr<SocketIoTransportPort>{std::make_unique<StreamProxy>(stream)};
    }

    DrillClock& clock() noexcept override { return fake_clock; }
    void out(std::string_view line) noexcept override { out_lines.emplace_back(line); }
    void err(std::string_view line) noexcept override { err_lines.emplace_back(line); }

    [[nodiscard]] int touches() const noexcept
    {
        return credential_reads + rest_transports + stream_transports;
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
    FakeStream stream;
    std::optional<DrillCredentialFailure> credential_failure;
    std::optional<StartupError> rest_startup_failure;
    std::optional<SocketIoOptions> stream_options;
    std::optional<StreamConfig> stream_config;
    int credential_reads{0};
    int rest_transports{0};
    int stream_transports{0};
    std::vector<std::string> out_lines;
    std::vector<std::string> err_lines;
};

int run(FakeEnvironment& env, const std::vector<std::string>& args)
{
    const std::vector<std::string_view> views = view_of(args);
    return run_xts_md_cli(views, env);
}

std::vector<XtsMdStep> steps_of(const XtsMdReport& r)
{
    std::vector<XtsMdStep> out;
    for (const auto& s : r.steps) {
        out.push_back(s.step);
    }
    return out;
}

std::vector<DrillStepResult> results_of(const XtsMdReport& r)
{
    std::vector<DrillStepResult> out;
    for (const auto& s : r.steps) {
        out.push_back(s.result);
    }
    return out;
}

const std::vector<XtsMdStep> all_steps{XtsMdStep::LOGIN,  XtsMdStep::CONNECT,
                                       XtsMdStep::SUBSCRIBE, XtsMdStep::STREAM,
                                       XtsMdStep::UNSUBSCRIBE, XtsMdStep::LOGOUT};

constexpr auto P = DrillStepResult::PASS;
constexpr auto F = DrillStepResult::FAIL;
constexpr auto S = DrillStepResult::SKIPPED;

bool has_header(const HttpRequest& r, std::string_view name, std::string_view value)
{
    for (const HttpHeader& h : r.headers) {
        if (h.name == name && h.value == value) {
            return true;
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
// Command line
// ---------------------------------------------------------------------------

void test_arguments()
{
    const auto ok = parse(full_args());
    const auto* o = std::get_if<XtsMdOptions>(&ok);
    check(o != nullptr, "full command line parsed");
    if (o != nullptr) {
        check(o->execute && o->auth_id == gate_id && o->login_path == "/a/in" &&
                  o->subscription_path == "/i/sub" && o->logout_path == "/a/out",
              "flags kept");
        check(o->instruments ==
                      std::vector<XtsMdInstrument>{XtsMdInstrument{2, 35001}, XtsMdInstrument{1, 26000}} &&
                  o->codes == std::vector<std::uint16_t>{1501, 1502},
              "instruments and codes parsed");
        check(o->duration == milliseconds{2000} && o->connect_timeout == milliseconds{500},
              "durations parsed");
        check(o->config.get(key_rest_base_uri) == base_uri && o->config.get(key_socketio_uri) == socket_uri,
              "URIs placed under their configuration keys");
    }
    const auto defaults = parse(without(without(full_args(), "--duration-ms"), "--connect-timeout-ms"));
    const auto* d = std::get_if<XtsMdOptions>(&defaults);
    check(d != nullptr && d->duration == default_xmd_duration &&
              d->connect_timeout == default_xmd_connect_timeout,
          "duration and connect timeout defaults");

    for (const std::string_view flag :
         {flag_xmd_rest_base_uri, flag_xmd_login_path, flag_xmd_subscription_path,
          flag_xmd_logout_path, flag_xmd_socket_uri, flag_xmd_instruments, flag_xmd_codes}) {
        check(refused_with(without(full_args(), flag), DrillArgError::INCOMPLETE, flag),
              "missing required flag refused: " + std::string{flag});
    }
    const std::vector<std::pair<std::string_view, std::string>> bad = {
        {"--rest-base-uri", "--rest-base-uri=http://md.example.com/x"},
        {"--rest-base-uri", "--rest-base-uri=https://md.example.com/x?a=1"},
        {"--socket-uri", "--socket-uri=https://md.example.com/sio"},
        {"--socket-uri", "--socket-uri=wss://md.example.com/sio?EIO=3"},
        {"--login-path", "--login-path=a/in"},
        {"--login-path", "--login-path=/a/in?x"},
        {"--logout-path", "--logout-path=/a b"},
        {"--instruments", "--instruments="},
        {"--instruments", "--instruments=2"},
        {"--instruments", "--instruments=256:1"},
        {"--instruments", "--instruments=2:9007199254740992"},
        {"--instruments", "--instruments=2:1,2:1"},
        {"--instruments", "--instruments=2:-1"},
        {"--instruments", "--instruments=2:1,"},
        {"--codes", "--codes=0"},
        {"--codes", "--codes=65536"},
        {"--codes", "--codes=1501,1501"},
        {"--codes", "--codes=1,2,3,4,5,6,7,8,9"},
        {"--codes", "--codes=15a"},
        {"--duration-ms", "--duration-ms=999"},
        {"--duration-ms", "--duration-ms=3600001"},
        {"--connect-timeout-ms", "--connect-timeout-ms=99"},
        {"--connect-timeout-ms", "--connect-timeout-ms=60001"},
        {"--auth-id", "--auth-id=has space"},
    };
    for (const auto& [prefix, value] : bad) {
        check(refused_with(with(full_args(), prefix, value), DrillArgError::INVALID_VALUE),
              "invalid value refused: " + value);
    }
    check(parse_xts_md_instruments("2:9007199254740991").has_value(),
          "largest exact instrument id accepted");
    std::string many;
    for (std::size_t i = 0; i < max_xmd_instruments; ++i) {
        many += (i == 0 ? "" : ",") + std::string{"2:"} + std::to_string(i);
    }
    check(parse_xts_md_instruments(many).has_value() &&
              !parse_xts_md_instruments(many + ",2:99999").has_value(),
          "instrument count limit");

    auto args = full_args();
    args.push_back("--codes=1");
    check(refused_with(args, DrillArgError::DUPLICATE, flag_xmd_codes), "duplicate flag refused");
    args = full_args();
    args.push_back("--execute-feed");
    check(refused_with(args, DrillArgError::DUPLICATE, flag_execute_feed), "duplicate execute refused");
    args = full_args();
    args.push_back("--execute-feed=yes");
    check(refused_with(args, DrillArgError::MALFORMED, flag_execute_feed), "execute with a value refused");
    args = full_args();
    args.push_back("--LT_SOCKETIO_URI=wss://md.example.com/x");
    check(refused_with(args, DrillArgError::UNKNOWN_ARGUMENT), "URI key through LT_ refused");
    args = full_args();
    args.push_back("--LT_REST_BASE_URI=https://md.example.com/x");
    check(refused_with(args, DrillArgError::UNKNOWN_ARGUMENT), "base URI key through LT_ refused");
    args = full_args();
    args.push_back("--order-path=/o");
    check(refused_with(args, DrillArgError::UNKNOWN_ARGUMENT), "unknown flag refused");
    args = full_args();
    args.push_back("positional");
    check(refused_with(args, DrillArgError::UNKNOWN_ARGUMENT), "positional argument refused");
    args = full_args();
    args.push_back("--LT_XMD_ENGINE_IO=4");
    const auto passed = parse(args);
    check(std::holds_alternative<XtsMdOptions>(passed) &&
              std::get<XtsMdOptions>(passed).config.get(key_xmd_engine_io) == "4",
          "LT_ key passed through");

    const auto guard_off = parse(without(full_args(), "--execute-feed"));
    check(std::holds_alternative<XtsMdOptions>(guard_off) &&
              check_xts_md_guard(std::get<XtsMdOptions>(guard_off)) ==
                  DrillGuardRefusal::EXECUTE_FLAG_MISSING,
          "guard: execute flag missing");
    const auto no_auth = parse(without(full_args(), "--auth-id"));
    check(std::holds_alternative<XtsMdOptions>(no_auth) &&
              check_xts_md_guard(std::get<XtsMdOptions>(no_auth)) == DrillGuardRefusal::AUTH_ID_MISSING,
          "guard: auth id missing");
    check(o != nullptr && !check_xts_md_guard(*o), "guard: both given");
}

// ---------------------------------------------------------------------------
// Vocabulary
// ---------------------------------------------------------------------------

void test_vocabulary()
{
    const XtsMdVocabulary v = vocabulary();
    check(v.session.app_key_field == "fa" && v.session.secret_field == "fs" &&
              v.session.static_fields ==
                  std::vector<std::pair<std::string, std::string>>{{"src", "WB"}} &&
              v.session.token_path == std::vector<std::string>{"result", "tk"} &&
              v.user_path == std::vector<std::string>{"result", "uid"} &&
              v.session.auth_header == "X-Synth-Auth",
          "session vocabulary");
    check(v.instruments_field == "ins" && v.segment_field == "seg" && v.instrument_field == "iid" &&
              v.code_field == "mc",
          "subscription vocabulary");
    check(v.socket_token_param == "tkp" && v.socket_user_param == "uidp" &&
              v.socket_static_params ==
                  std::vector<std::pair<std::string, std::string>>{{"fmt", "Bin"}, {"mode", "Full"}} &&
              v.namespace_name == "/" &&
              v.events == std::vector<std::string>{"1105", "bin-ev"} &&
              v.engine_io == EngineIoVersion::V3,
          "stream vocabulary");

    for (const std::string_view key :
         {key_xmd_app_key_field, key_xmd_secret_field, key_xmd_token_path, key_xmd_user_path,
          key_xmd_auth_header, key_xmd_instruments_field, key_xmd_segment_field,
          key_xmd_instrument_field, key_xmd_code_field, key_xmd_socket_token_param,
          key_xmd_socket_user_param, key_xmd_namespace, key_xmd_events, key_xmd_engine_io}) {
        MapConfigSource source;
        set_vocabulary(source);
        source.set(std::string{key}, "");
        const auto r = load_xts_md_vocabulary(source);
        check(std::holds_alternative<ConfigError>(r) &&
                  std::get<ConfigError>(r) == ConfigError{ConfigErrorKind::MISSING, std::string{key}},
              "empty key is MISSING: " + std::string{key});
    }
    const std::vector<std::pair<std::string_view, std::string>> invalid = {
        {key_xmd_app_key_field, "a-b"},
        {key_xmd_secret_field, "fa"},
        {key_xmd_session_static_fields, "fa:x"},
        {key_xmd_session_static_fields, "src"},
        {key_xmd_session_static_fields, "src:a b"},
        {key_xmd_token_path, "result..tk"},
        {key_xmd_user_path, "result.tk"},
        {key_xmd_auth_header, "X Auth"},
        {key_xmd_instrument_field, "seg"},
        {key_xmd_code_field, "ins"},
        {key_xmd_socket_user_param, "tkp"},
        {key_xmd_socket_static_params, "tkp:x"},
        {key_xmd_socket_static_params, "EIO:4"},
        {key_xmd_socket_static_params, "transport:polling"},
        {key_xmd_socket_static_params, ""},
        {key_xmd_namespace, "md"},
        {key_xmd_namespace, "/m d"},
        {key_xmd_namespace, "//"},
        {key_xmd_events, "1105,1105"},
        {key_xmd_events, "a b"},
        {key_xmd_events, "a,"},
        {key_xmd_events, "x\"y"},
        {key_xmd_engine_io, "5"},
        {key_xmd_engine_io, "v3"},
    };
    for (const auto& [key, value] : invalid) {
        MapConfigSource source;
        set_vocabulary(source);
        source.set(std::string{key}, value);
        const auto r = load_xts_md_vocabulary(source);
        check(std::holds_alternative<ConfigError>(r) &&
                  std::get<ConfigError>(r) ==
                      ConfigError{ConfigErrorKind::INVALID_VALUE, std::string{key}},
              "invalid value refused: " + std::string{key} + "=" + value);
    }
    MapConfigSource source;
    set_vocabulary(source);
    source.set(std::string{key_xmd_engine_io}, "4");
    source.set(std::string{key_xmd_namespace}, "/md");
    const auto v4 = load_xts_md_vocabulary(source);
    check(std::holds_alternative<XtsMdVocabulary>(v4) &&
              std::get<XtsMdVocabulary>(v4).engine_io == EngineIoVersion::V4 &&
              std::get<XtsMdVocabulary>(v4).namespace_name == "/md",
          "Engine.IO 4 and a named namespace accepted");
    check(xts_md_credential_names.rest_app_key == "XTS_MD_APP_KEY" &&
              xts_md_credential_names.rest_secret_key == "XTS_MD_SECRET",
          "credential variable names (the probe launcher's)");
}

// ---------------------------------------------------------------------------
// Composition
// ---------------------------------------------------------------------------

void test_composition()
{
    const XtsMdVocabulary v = vocabulary();
    const std::vector<XtsMdInstrument> instruments{{2, 35001}, {1, 26000}};
    check(XtsMdFeed::compose_subscription_body(v, instruments, 1501) ==
              R"({"ins":[{"seg":2,"iid":35001},{"seg":1,"iid":26000}],"mc":1501})",
          "subscription body");
    const auto token = Credential::create(std::string{token_value});
    const auto user = Credential::create(std::string{user_value});
    const auto s = XtsMdFeed::compose_stream_subscription(v, *token, *user);
    check(s.has_value() && s->namespace_name == "/" &&
              s->events == std::vector<std::string>{"1105", "bin-ev"} &&
              s->parameters == std::vector<SocketIoParameter>{{"tkp", std::string{token_value}},
                                                              {"uidp", std::string{user_value}},
                                                              {"fmt", "Bin"},
                                                              {"mode", "Full"}},
          "stream subscription: token, user id, static parameters");
    check(s.has_value() && SocketIoProtocol::validate(*s), "the transport accepts the subscription");
    check(to_string(XtsMdStep::LOGIN) == "LOGIN" && to_string(XtsMdStep::LOGOUT) == "LOGOUT" &&
              to_string(static_cast<XtsMdStep>(9)) == "INVALID",
          "step names");
}

// ---------------------------------------------------------------------------
// Session
// ---------------------------------------------------------------------------

struct Session {
    FakeClock clock;
    FakeRest rest{clock};
    FakeStream stream{clock};
    XtsMdPlan p = plan();

    XtsMdReport go()
    {
        const DrillRestCredentials c = credentials();
        return XtsMdFeed::run(p, rest, c, stream, clock);
    }
};

void test_session_pass()
{
    Session s;
    s.rest.respond(200, std::string{login_ok});
    for (int i = 0; i < 5; ++i) {
        s.rest.respond(200);  // Two subscribes, two unsubscribes, logout.
    }
    s.stream.script_feed();
    const XtsMdReport r = s.go();
    check(steps_of(r) == all_steps && results_of(r) == std::vector<DrillStepResult>{P, P, P, P, P, P},
          "every step passes");
    check(r.passed(), "report passed");
    check(r.render_summary() == "xts_md summary=PASS steps=6 failed=0 skipped=0", "summary line");
    if (r.steps.size() == 6) {
        const XtsMdStepReport& stream = r.steps[3];
        check(stream.stream ==
                  XtsMdStreamCounts{1, 3, 2, 3, 6, 1, 1},
              "stream counts: connected, events, binary events, attachments, bytes, heartbeat, close");
        check(r.steps[1].latency == milliseconds{50}, "connect latency");
        check(r.steps[2].codes_ok == 2u && r.steps[2].codes_tried == 2u &&
                  r.steps[4].codes_ok == 2u && r.steps[4].codes_tried == 2u,
              "codes subscribed and unsubscribed");
        check(stream.latency == milliseconds{2000}, "stream ran for the planned duration");
        check(r.steps[3].render() ==
                  "xts_md step=STREAM result=PASS latency_ms=2000 connected=1 events=3 binary_events=2 "
                  "attachments=3 attachment_bytes=6 heartbeats=1 disconnects=1",
              "stream line");
    }

    const auto& q = s.rest.requests;
    check(q.size() == 6, "six REST requests");
    if (q.size() == 6) {
        check(q[0].operation == xmd_operation_login && q[0].method == HttpMethod::POST &&
                  q[0].target == std::string{base_uri} + "/a/in" &&
                  q[0].body == R"({"fa":"SYNMDAPP1","fs":"s\"q\\2","src":"WB"})" &&
                  has_header(q[0], "Content-Type", "application/json") && q[0].headers.size() == 1,
              "login request: injected members, credentials JSON-escaped, no token header");
        for (std::size_t i : {1U, 2U}) {
            check(q[i].operation == xmd_operation_subscribe && q[i].method == HttpMethod::POST &&
                      q[i].target == std::string{base_uri} + "/i/sub",
                  "subscribe request");
        }
        check(q[1].body == R"({"ins":[{"seg":2,"iid":35001},{"seg":1,"iid":26000}],"mc":1501})" &&
                  q[2].body == R"({"ins":[{"seg":2,"iid":35001},{"seg":1,"iid":26000}],"mc":1502})",
              "one subscription body per code");
        for (std::size_t i : {3U, 4U}) {
            check(q[i].operation == xmd_operation_unsubscribe && q[i].method == HttpMethod::PUT &&
                      q[i].body == q[i - 2].body,
                  "unsubscribe request mirrors its subscribe");
        }
        check(q[5].operation == xmd_operation_logout && q[5].method == HttpMethod::DELETE_ &&
                  q[5].target == std::string{base_uri} + "/a/out" && q[5].body.empty(),
              "logout request");
        // The recorded requests were copied before the session wiped its own
        // buffers, so the header shows what was sent.
        bool tokens = true;
        for (std::size_t i = 1; i < q.size(); ++i) {
            tokens = tokens && has_header(q[i], "X-Synth-Auth", token_value);
        }
        check(tokens, "every request after login carries the token in the injected header");
    }
    check(s.stream.opens == 1 && s.stream.closes == 1, "stream opened and closed once");
    check(s.stream.opened_with.has_value() &&
              s.stream.opened_with->parameters.size() == 4 &&
              s.stream.opened_with->parameters[0].value == token_value &&
              s.stream.opened_with->parameters[1].value == user_value,
          "stream opened with the token and the user id");
    // The stream is open before the first subscription (no first tick lost).
    check(s.stream.opened_at <= s.clock.now(), "stream opened before subscribing");
    for (const XtsMdStepReport& step : r.steps) {
        const std::string line = step.render();
        check(line.find(token_value) == std::string::npos &&
                  line.find(user_value) == std::string::npos &&
                  line.find(cred_a) == std::string::npos && line.find("35001") == std::string::npos &&
                  line.find("1105") == std::string::npos && line.find("md.example.com") == std::string::npos,
              "report line carries no secret, instrument, event name, or host: " + line);
    }
}

void test_session_failures()
{
    {
        Session s;
        s.rest.respond(401);
        const XtsMdReport r = s.go();
        check(results_of(r) == std::vector<DrillStepResult>{F, S, S, S, S, S} &&
                  r.steps[0].http_status == 401 && r.steps[0].error == DrillError::HTTP_STATUS_UNEXPECTED,
              "login refused: nothing else runs");
        check(s.stream.opens == 0 && s.rest.requests.size() == 1, "no stream, no logout without a token");
    }
    {
        Session s;
        s.rest.respond(200, R"({"type":"success","result":{"tk":"MDTOKSYN7"}})");
        const XtsMdReport r = s.go();
        check(results_of(r) == std::vector<DrillStepResult>{F, S, S, S, S, S} &&
                  r.steps[0].error == DrillError::FIELD_MISSING,
              "login without a user id fails");
    }
    {
        Session s;
        s.rest.fail(TransportFailure::NOT_SENT);
        const XtsMdReport r = s.go();
        check(r.steps[0].error == DrillError::TRANSPORT_NOT_SENT, "login not sent");
    }
    {
        // The stream never connects: no subscription, but a logout.
        Session s;
        s.rest.respond(200, std::string{login_ok});
        s.rest.respond(200);
        const XtsMdReport r = s.go();
        check(results_of(r) == std::vector<DrillStepResult>{P, F, S, S, S, P} &&
                  r.steps[1].error == DrillError::FEED_NOT_CONNECTED &&
                  r.steps[1].latency == milliseconds{500},
              "connect timeout: subscribe and stream skipped, logout runs");
        check(s.rest.requests.size() == 2 && s.rest.requests[1].method == HttpMethod::DELETE_ &&
                  s.stream.closes == 1,
              "only the logout followed; the stream was closed");
    }
    {
        Session s;
        s.stream.open_status = SocketIoOpenStatus::NOT_STARTED;
        s.rest.respond(200, std::string{login_ok});
        s.rest.respond(200);
        const XtsMdReport r = s.go();
        check(results_of(r) == std::vector<DrillStepResult>{P, F, S, S, S, P} &&
                  r.steps[1].error == DrillError::FEED_NOT_STARTED,
              "stream not started: logout runs");
    }
    {
        // One code refused: no stream, and only the subscribed code is
        // unsubscribed.
        Session s;
        s.rest.respond(200, std::string{login_ok});
        s.rest.respond(200);
        s.rest.respond(400);
        s.rest.respond(200);
        s.rest.respond(200);
        s.stream.script_feed();
        const XtsMdReport r = s.go();
        check(results_of(r) == std::vector<DrillStepResult>{P, P, F, S, P, P} &&
                  r.steps[2].codes_ok == 1u && r.steps[2].codes_tried == 2u &&
                  r.steps[2].http_status == 400 &&
                  r.steps[2].error == DrillError::HTTP_STATUS_UNEXPECTED,
              "partial subscription fails the step");
        check(r.steps[4].codes_tried == 1u && s.rest.requests.size() == 5 &&
                  s.rest.requests[3].method == HttpMethod::PUT &&
                  s.rest.requests[3].body.find("\"mc\":1501") != std::string::npos,
              "only the subscribed code is unsubscribed");
        check(s.stream.closes == 1, "stream closed");
    }
    {
        // A connected stream with no binary event fails the stream step,
        // and clean-up still runs.
        Session s;
        s.rest.respond(200, std::string{login_ok});
        for (int i = 0; i < 5; ++i) {
            s.rest.respond(200);
        }
        s.stream.push(milliseconds{10}, SocketIoFrameKind::CONNECTED);
        s.stream.push(milliseconds{20}, SocketIoFrameKind::EVENT, "1105");
        const XtsMdReport r = s.go();
        check(results_of(r) == std::vector<DrillStepResult>{P, P, P, F, P, P} &&
                  r.steps[3].error == DrillError::FEED_NOT_CONNECTED && !r.passed(),
              "no binary event: stream fails, clean-up runs");
    }
    {
        Session s;
        s.rest.respond(200, std::string{login_ok});
        for (int i = 0; i < 4; ++i) {
            s.rest.respond(200);
        }
        s.rest.respond(500);
        s.stream.script_feed();
        const XtsMdReport r = s.go();
        check(results_of(r) == std::vector<DrillStepResult>{P, P, P, P, P, F} && !r.passed() &&
                  r.render_summary() == "xts_md summary=FAIL steps=6 failed=1 skipped=0",
              "logout refused: the session fails");
    }
    {
        // Unsubscribe lost: still logs out.
        Session s;
        s.rest.respond(200, std::string{login_ok});
        s.rest.respond(200);
        s.rest.respond(200);
        s.rest.fail(TransportFailure::OUTCOME_UNKNOWN);
        s.rest.respond(200);
        s.rest.respond(200);
        s.stream.script_feed();
        const XtsMdReport r = s.go();
        check(results_of(r) == std::vector<DrillStepResult>{P, P, P, P, F, P} &&
                  r.steps[4].error == DrillError::TRANSPORT_OUTCOME_UNKNOWN &&
                  r.steps[4].codes_ok == 1u,
              "unsubscribe lost for one code: the other is still unsubscribed, logout runs");
    }
}

// ---------------------------------------------------------------------------
// Command-line driver
// ---------------------------------------------------------------------------

void test_cli()
{
    {
        FakeEnvironment env;
        check(run(env, without(full_args(), "--execute-feed")) == xts_md_exit_refused &&
                  env.touches() == 0 && env.rest.requests.empty(),
              "guard refused: no credential, no transport");
        check(env.all_output().find("guard=EXECUTE_FLAG_MISSING") != std::string::npos,
              "guard refusal named");
    }
    {
        FakeEnvironment env;
        check(run(env, without(full_args(), "--auth-id")) == xts_md_exit_refused && env.touches() == 0,
              "missing auth id refused");
    }
    {
        FakeEnvironment env;
        check(run(env, with(full_args(), "--codes", "--codes=0")) == xts_md_exit_refused &&
                  env.touches() == 0,
              "argument refusal: no credential, no transport");
        check(env.all_output().find("argument_error=INVALID_VALUE") != std::string::npos &&
                  env.all_output().find("flag=--codes") != std::string::npos,
              "argument refusal names the flag");
    }
    {
        FakeEnvironment env;
        env.config.set(std::string{key_xmd_engine_io}, "");
        check(run(env, full_args()) == xts_md_exit_setup_failed && env.touches() == 0,
              "missing vocabulary key: no credential, no transport");
        check(env.all_output().find("key=LT_XMD_ENGINE_IO") != std::string::npos,
              "configuration refusal names the key");
    }
    {
        FakeEnvironment env;
        env.config.set(std::string{limit_specs[0].key}, "1");
        check(run(env, full_args()) == xts_md_exit_setup_failed && env.touches() == 0,
              "out-of-range limit: no credential, no transport");
    }
    {
        FakeEnvironment env;
        env.credential_failure = DrillCredentialFailure{DrillCredentialError::MISSING, "XTS_MD_APP_KEY"};
        check(run(env, full_args()) == xts_md_exit_setup_failed && env.credential_reads == 1 &&
                  env.rest_transports == 0 && env.stream_transports == 0,
              "credential failure: no transport");
        check(env.all_output().find("variable=XTS_MD_APP_KEY") != std::string::npos,
              "credential refusal names the variable");
    }
    {
        FakeEnvironment env;
        env.rest_startup_failure = StartupError{StartupErrorKind::SESSION_FAILED, 12007};
        check(run(env, full_args()) == xts_md_exit_setup_failed && env.stream_transports == 0 &&
                  env.all_output().find("os_error=12007") != std::string::npos,
              "REST start-up failure");
    }
    {
        FakeEnvironment env;
        env.rest.respond(200, std::string{login_ok});
        for (int i = 0; i < 5; ++i) {
            env.rest.respond(200);
        }
        env.stream.script_feed();
        check(run(env, full_args()) == xts_md_exit_pass, "full run passes");
        check(env.stream_options == SocketIoOptions{EngineIoVersion::V3, true},
              "stream created with the injected Engine.IO version and binary events");
        check(env.stream_config.has_value() && env.stream_config->uri.host == "md.example.com" &&
                  env.stream_config->uri.path_and_query == "/synthmd/sio",
              "stream configured with the socket URI");
        check(env.out_lines.size() == 7 &&
                  env.out_lines.back() == "xts_md summary=PASS steps=6 failed=0 skipped=0",
              "six step lines and a summary");
        const std::string all = env.all_output();
        check(all.find(token_value) == std::string::npos && all.find(user_value) == std::string::npos &&
                  all.find(cred_a) == std::string::npos && all.find(gate_id) == std::string::npos &&
                  all.find("md.example.com") == std::string::npos &&
                  all.find("/i/sub") == std::string::npos && all.find("35001") == std::string::npos &&
                  all.find("bin-ev") == std::string::npos,
              "output carries no secret, auth id, URI, path, instrument, or event name");
    }
    {
        FakeEnvironment env;
        env.rest.respond(401);
        check(run(env, full_args()) == xts_md_exit_step_failed, "failed step: exit 1");
    }
    check(xts_md_usage().find("XTS_MD_APP_KEY") != std::string_view::npos &&
              xts_md_usage().find("TPLAT-088") != std::string_view::npos,
          "usage names the credential variables and the run gate");
}

}  // namespace

int main()
{
    test_arguments();
    test_vocabulary();
    test_composition();
    test_session_pass();
    test_session_failures();
    test_cli();
    return lt_test::finish("test_xts_md_feed");
}
