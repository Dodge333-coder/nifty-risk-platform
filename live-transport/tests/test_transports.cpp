// The three transports at their offline boundaries (ADR-0005 H3-H8, H10;
// spec section 5):
// - REST: every refusal before the network stack (NOT_SENT), the closed
//   window, the send-window fence (RequestSlot), and telemetry redaction.
//   No request that passes the checks is ever sent.
// - Streams: the supervisor, the Engine.IO / Socket.IO protocol, and the
//   DhanHQ feed protocol, driven through in-memory links. No socket is
//   opened; the WinHTTP connector is never used here.

#include "test_support.hpp"

#include <live_transport/win_dhan_feed_transport.hpp>
#include <live_transport/win_http_rest_transport.hpp>
#include <live_transport/win_websocket_io_transport.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace live_transport;
using namespace trading_platform::adapters;
using lt_test::check;
using std::chrono::milliseconds;

namespace {

// ---------------------------------------------------------------------------
// Fakes
// ---------------------------------------------------------------------------

class CollectingSink final : public TelemetrySink {
  public:
    void record(const TelemetryRecord& record) noexcept override
    {
        try {
            std::lock_guard lock{mutex_};
            lines_.push_back(record.render());
        } catch (...) {
        }
    }
    std::vector<std::string> lines() const
    {
        std::lock_guard lock{mutex_};
        return lines_;
    }

  private:
    mutable std::mutex mutex_;
    std::vector<std::string> lines_;
};

class ZeroRandom final : public RandomSource {
  public:
    std::uint64_t next() noexcept override { return 0; }
};

struct ScriptedMessage {
    detail::LinkMessageKind kind;
    std::string text;
};

// Shared state of one in-memory link, kept by the test after the connector
// hands the link over.
struct LinkState {
    std::mutex mutex;
    std::condition_variable cv;
    std::deque<ScriptedMessage> incoming;
    bool close_when_drained{true};  // false: block until abort().
    bool aborted{false};
    std::vector<std::string> sent;
};

class FakeLink final : public detail::StreamLink {
  public:
    explicit FakeLink(std::shared_ptr<LinkState> state) : state_{std::move(state)} {}

    bool send_text(std::string_view text) noexcept override
    {
        std::lock_guard lock{state_->mutex};
        if (state_->aborted) {
            return false;
        }
        state_->sent.emplace_back(text);
        return true;
    }

    detail::LinkReceiveStatus receive(std::string& message,
                                      detail::LinkMessageKind& kind) noexcept override
    {
        std::unique_lock lock{state_->mutex};
        state_->cv.wait(lock, [this] {
            return state_->aborted || !state_->incoming.empty() || state_->close_when_drained;
        });
        if (state_->aborted) {
            return detail::LinkReceiveStatus::FAILED;
        }
        if (state_->incoming.empty()) {
            return detail::LinkReceiveStatus::CLOSED;
        }
        message = state_->incoming.front().text;
        kind = state_->incoming.front().kind;
        state_->incoming.pop_front();
        return detail::LinkReceiveStatus::MESSAGE;
    }

    void abort() noexcept override
    {
        {
            std::lock_guard lock{state_->mutex};
            state_->aborted = true;
        }
        state_->cv.notify_all();
    }

    std::uint32_t last_error() const noexcept override { return 0; }

  private:
    std::shared_ptr<LinkState> state_;
};

// Each connect() takes the next scripted link; nullptr (or an exhausted
// script) is a failed attempt.
struct ConnectorState {
    std::mutex mutex;
    std::deque<std::shared_ptr<LinkState>> script;
    std::vector<std::string> targets;
    int connects{0};
};

class FakeConnector final : public detail::StreamConnector {
  public:
    explicit FakeConnector(std::shared_ptr<ConnectorState> state) : state_{std::move(state)} {}

    std::unique_ptr<detail::StreamLink> connect(std::string_view target,
                                                std::uint32_t& os_error) noexcept override
    {
        std::lock_guard lock{state_->mutex};
        ++state_->connects;
        state_->targets.emplace_back(target);
        if (state_->script.empty() || !state_->script.front()) {
            if (!state_->script.empty()) {
                state_->script.pop_front();
            }
            os_error = 12029;
            return nullptr;
        }
        auto link = std::make_unique<FakeLink>(state_->script.front());
        state_->script.pop_front();
        return link;
    }
    void cancel() noexcept override {}
    void rearm() noexcept override {}

  private:
    std::shared_ptr<ConnectorState> state_;
};

std::shared_ptr<LinkState> scripted_link(std::vector<ScriptedMessage> messages,
                                         bool close_when_drained = true)
{
    auto link = std::make_shared<LinkState>();
    link->incoming.assign(messages.begin(), messages.end());
    link->close_when_drained = close_when_drained;
    return link;
}

ScriptedMessage text(std::string s)
{
    return {detail::LinkMessageKind::TEXT, std::move(s)};
}

ScriptedMessage binary(std::string s)
{
    return {detail::LinkMessageKind::BINARY, std::move(s)};
}

StreamConfig test_stream_config(milliseconds keepalive, std::uint32_t attempts,
                                std::uint32_t queue_frames)
{
    StreamConfig config{};
    config.uri = std::get<Endpoint>(parse_endpoint("wss://stream.example.net/feed?v=4", Scheme::WSS));
    config.limits = StreamLimits{milliseconds{1000}, milliseconds{1000}, milliseconds{1000},
                                 keepalive,          milliseconds{100},  milliseconds{100},
                                 attempts,           queue_frames};
    return config;
}

// Polls until `count` frames have arrived or two seconds pass.
template <typename Transport, typename Frame>
std::vector<Frame> collect(Transport& transport, std::size_t count)
{
    std::vector<Frame> frames;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{2};
    while (frames.size() < count && std::chrono::steady_clock::now() < deadline) {
        if (auto f = transport.poll()) {
            frames.push_back(std::move(*f));
        } else {
            std::this_thread::sleep_for(milliseconds{1});
        }
    }
    return frames;
}

// After the expected frames, nothing else arrives for a while.
template <typename Transport> bool stays_quiet(Transport& transport)
{
    std::this_thread::sleep_for(milliseconds{50});
    return !transport.poll().has_value();
}

// ---------------------------------------------------------------------------
// REST
// ---------------------------------------------------------------------------

Endpoint rest_base()
{
    return std::get<Endpoint>(parse_endpoint("https://api.example.com/v1", Scheme::HTTPS));
}

HttpRequest request_to(std::string target)
{
    return HttpRequest{"place_order", HttpMethod::POST, std::move(target),
                       {HttpHeader{"Content-Type", "application/json"}}, "{}"};
}

void test_check_request()
{
    const Endpoint base = rest_base();
    check(!check_request(request_to("https://api.example.com/v1/orders"), base),
          "valid request passes the pre-network checks (never sent here)");
    check(!check_request(request_to("https://API.example.com:443/v1/orders?x=1"), base),
          "same origin in another spelling passes");

    auto reason = [&](HttpRequest r) { return check_request(r, base); };
    check(reason(request_to("http://api.example.com/v1/orders")) == RefusalReason::INVALID_TARGET,
          "non-TLS scheme refused (NOT_SENT)");
    check(reason(request_to("wss://api.example.com/v1/orders")) == RefusalReason::INVALID_TARGET,
          "wss target refused for REST");
    check(reason(request_to("/v1/orders")) == RefusalReason::INVALID_TARGET,
          "relative target refused");
    check(reason(request_to("https://user@api.example.com/v1/orders")) ==
              RefusalReason::INVALID_TARGET,
          "user information refused");
    check(reason(request_to("https://api.example.com/v1/orders#f")) == RefusalReason::INVALID_TARGET,
          "fragment refused");
    check(reason(request_to("https://api.example.net/v1/orders")) == RefusalReason::ORIGIN_MISMATCH,
          "other host refused");
    check(reason(request_to("https://api.example.com:8443/v1/orders")) ==
              RefusalReason::ORIGIN_MISMATCH,
          "other port refused");
    check(reason(request_to("https://api.example.com/v2/orders")) == RefusalReason::ORIGIN_MISMATCH,
          "path outside the injected base refused");

    HttpRequest r = request_to("https://api.example.com/v1/orders");
    r.operation.clear();
    check(reason(r) == RefusalReason::INVALID_OPERATION, "empty operation refused");

    r = request_to("https://api.example.com/v1/orders");
    r.method = static_cast<HttpMethod>(9);
    check(reason(r) == RefusalReason::INVALID_METHOD, "unknown method refused");

    for (const HttpHeader& h :
         {HttpHeader{"X-A", "v\r\nX-Injected: 1"}, HttpHeader{"Bad Name", "v"},
          HttpHeader{"X-A", "caf\xc3\xa9"}, HttpHeader{"", "v"}, HttpHeader{"Content-Length", "2"},
          HttpHeader{"host", "api.example.net"}, HttpHeader{"Transfer-Encoding", "chunked"}}) {
        r = request_to("https://api.example.com/v1/orders");
        r.headers.push_back(h);
        check(reason(r) == RefusalReason::INVALID_HEADER, "invalid header refused: " + h.name);
    }

    r = request_to("https://api.example.com/v1/orders");
    r.body.assign(max_request_body_bytes + 1, 'x');
    check(reason(r) == RefusalReason::BODY_TOO_LARGE, "oversized body refused");
}

void test_rest_transport_refusals()
{
    CollectingSink sink;
    RestConfig config{rest_base(), std::nullopt,
                      RestLimits{milliseconds{500}, milliseconds{1000}, milliseconds{1000},
                                 milliseconds{1000}, milliseconds{500}}};

    RestConfig bad = config;
    bad.limits.send_window = milliseconds{6000};
    auto refused = WinHttpRestTransport::create(bad);
    check(std::holds_alternative<StartupError>(refused) &&
              std::get<StartupError>(refused).kind == StartupErrorKind::INVALID_CONFIGURATION,
          "send window above the 5000 ms ceiling refused at start-up");

    // Creating the transport opens a WinHTTP session and records the target;
    // neither opens a connection.
    auto created = WinHttpRestTransport::create(config, &sink);
    auto* transport = std::get_if<std::unique_ptr<WinHttpRestTransport>>(&created);
    check(transport != nullptr && *transport, "REST transport created (no connection)");
    if (transport == nullptr || !*transport) {
        return;
    }

    HttpRequest plain = request_to("http://api.example.com/v1/orders");
    plain.headers.push_back(HttpHeader{"Authorization", "synthetic-secret-1"});
    plain.body = "synthetic-body";
    const HttpResult r1 = (*transport)->send(plain);
    check(!r1.has_response() && r1.failure() == TransportFailure::NOT_SENT,
          "http target: NOT_SENT");

    const HttpResult r2 = (*transport)->send(request_to("https://api.example.net/v1/orders"));
    check(!r2.has_response() && r2.failure() == TransportFailure::NOT_SENT,
          "other origin: NOT_SENT");

    // A closed window refuses even a request that would pass every check.
    (*transport)->shutdown();
    const HttpResult r3 = (*transport)->send(request_to("https://api.example.com/v1/orders"));
    check(!r3.has_response() && r3.failure() == TransportFailure::NOT_SENT,
          "closed window: NOT_SENT before the network stack");

    const std::vector<std::string> lines = sink.lines();
    check(lines.size() == 3, "one telemetry record per send");
    if (lines.size() == 3) {
        check(lines[0].find("failure=NOT_SENT_INVALID_TARGET") != std::string::npos &&
                  lines[0].find("header=Authorization:<redacted>") != std::string::npos &&
                  lines[0].find("operation=place_order") != std::string::npos,
              "refusal telemetry: kind, operation, header names");
        check(lines[1].find("failure=NOT_SENT_ORIGIN_MISMATCH") != std::string::npos,
              "origin refusal telemetry");
        check(lines[2].find("failure=NOT_SENT_WINDOW_CLOSED") != std::string::npos,
              "closed window telemetry");
    }
    bool clean = true;
    for (const std::string& line : lines) {
        clean = clean && line.find("synthetic-secret-1") == std::string::npos &&
                line.find("synthetic-body") == std::string::npos &&
                line.find("example") == std::string::npos &&
                line.find("application/json") == std::string::npos;
    }
    check(clean, "telemetry carries no header value, body, host, or target");
}

void test_request_slot()
{
    {
        RequestSlot slot;
        check(slot.deliver(HttpResponse{200, {}, "a"}), "first delivery wins");
        check(!slot.deliver(HttpResponse{201, {}, "b"}), "second delivery discarded");
        check(!slot.fence(), "resolved slot cannot be fenced");
        const auto r = slot.take_response();
        check(r && r->status == 200 && r->body == "a", "response taken");
    }
    {
        RequestSlot slot;
        const auto state = slot.wait_until(std::chrono::steady_clock::now() + milliseconds{20});
        check(state == RequestSlot::State::FENCED, "window closes: slot fenced");
        check(!slot.deliver(HttpResponse{200, {}, "late"}), "late response discarded");
        check(!slot.take_response(), "a fenced slot has no response");
    }
    {
        RequestSlot slot;
        std::thread late{[&slot] {
            std::this_thread::sleep_for(milliseconds{80});
            slot.deliver(HttpResponse{200, {}, "late"});
        }};
        const auto state = slot.wait_until(std::chrono::steady_clock::now() + milliseconds{10});
        late.join();
        check(state == RequestSlot::State::FENCED && slot.state() == RequestSlot::State::FENCED,
              "a response after the window never resolves the slot");
    }
    {
        RequestSlot slot;
        std::thread early{[&slot] {
            std::this_thread::sleep_for(milliseconds{5});
            slot.deliver(HttpResponse{204, {HttpHeader{"X-A", "1"}}, ""});
        }};
        const auto state = slot.wait_until(std::chrono::steady_clock::now() + std::chrono::seconds{2});
        early.join();
        const auto r = slot.take_response();
        check(state == RequestSlot::State::RESPONDED && r && r->status == 204 &&
                  r->headers.size() == 1,
              "a response within the window resolves the slot");
    }
    {
        RequestSlot slot;
        check(slot.fail(12002), "failure recorded");
        check(slot.wait_until(std::chrono::steady_clock::now() + std::chrono::seconds{2}) ==
                      RequestSlot::State::FAILED &&
                  slot.os_error() == 12002,
              "failure is final (sent as OUTCOME_UNKNOWN)");
    }
}

// ---------------------------------------------------------------------------
// Socket.IO
// ---------------------------------------------------------------------------

SocketIoSubscription subscription(std::string ns = "/ns")
{
    return SocketIoSubscription{std::move(ns),
                                {"ev1", "ev2"},
                                {SocketIoParameter{"session", "synthetic.session+value"},
                                 SocketIoParameter{"userID", "SYNTH01"}}};
}

struct SocketIoHarness {
    std::shared_ptr<ConnectorState> connector = std::make_shared<ConnectorState>();
    CollectingSink sink;
    std::unique_ptr<WinWebSocketIoTransport> transport;

    SocketIoHarness(milliseconds keepalive, std::uint32_t attempts, std::uint32_t queue)
    {
        transport = WinWebSocketIoTransport::create_with(
            test_stream_config(keepalive, attempts, queue),
            std::make_unique<FakeConnector>(connector), std::make_unique<ZeroRandom>(), &sink);
    }

    void script(std::shared_ptr<LinkState> link)
    {
        std::lock_guard lock{connector->mutex};
        connector->script.push_back(std::move(link));
    }

    int connects()
    {
        std::lock_guard lock{connector->mutex};
        return connector->connects;
    }

    std::vector<SocketIoFrame> frames(std::size_t n)
    {
        return collect<WinWebSocketIoTransport, SocketIoFrame>(*transport, n);
    }
};

std::vector<SocketIoFrameKind> kinds(const std::vector<SocketIoFrame>& frames)
{
    std::vector<SocketIoFrameKind> out;
    for (const auto& f : frames) {
        out.push_back(f.kind);
    }
    return out;
}

void test_socketio_session()
{
    SocketIoHarness h{milliseconds{5000}, 2, 16};
    check(h.transport != nullptr, "Socket.IO transport created with a fake connector");
    if (!h.transport) {
        return;
    }
    auto link = scripted_link({
        text(R"(0{"sid":"s1","pingInterval":25000,"pingTimeout":20000})"),
        text(R"(40/ns,{"sid":"s2"})"),
        text("2"),
        text(R"(42/ns,["ev1",{"a":[1,2,{"b":"]"}]}])"),
        text(R"(42/ns,["other",1])"),
        text(R"(42/other,["ev1",1])"),
        text(R"(42/ns,17["ev2","x\"y",3])"),
        text("6"),
    });
    h.script(link);
    // Then both reconnect attempts fail (exhausted script).

    check(h.transport->open(subscription()) == SocketIoOpenStatus::STARTED, "open: STARTED");
    const auto frames = h.frames(7);
    check(kinds(frames) == std::vector<SocketIoFrameKind>{SocketIoFrameKind::CONNECTED,
                                                          SocketIoFrameKind::HEARTBEAT,
                                                          SocketIoFrameKind::EVENT,
                                                          SocketIoFrameKind::EVENT,
                                                          SocketIoFrameKind::DISCONNECTED,
                                                          SocketIoFrameKind::DISCONNECTED,
                                                          SocketIoFrameKind::DISCONNECTED},
          "connected, heartbeat, subscribed events only, one DISCONNECTED per attempt");
    if (frames.size() == 7) {
        check(frames[2].event_name == "ev1" && frames[2].payload == R"({"a":[1,2,{"b":"]"}]})",
              "event payload is the raw first argument");
        check(frames[3].event_name == "ev2" && frames[3].payload == R"("x\"y")",
              "acknowledgement id skipped; escaped text kept raw");
    }
    check(stays_quiet(*h.transport), "after the last attempt: stays disconnected");
    check(h.connects() == 3, "one connection plus the configured two reconnect attempts");
    {
        std::lock_guard lock{link->mutex};
        check(link->sent == std::vector<std::string>{"40/ns,", "3"},
              "namespace connect and pong sent; nothing else");
    }
    {
        std::lock_guard lock{h.connector->mutex};
        const std::string& target = h.connector->targets.front();
        check(target ==
                  "/feed?v=4&session=synthetic.session%2Bvalue&userID=SYNTH01&EIO=4&transport=websocket",
              "target: injected path, encoded parameters, Engine.IO v4");
        bool same = true;
        for (const std::string& t : h.connector->targets) {
            same = same && t == target;
        }
        check(same, "reconnects use the same target");
    }
    bool redacted = true;
    for (const std::string& line : h.sink.lines()) {
        redacted = redacted && line.find("synthetic") == std::string::npos &&
                   line.find("SYNTH01") == std::string::npos && line.find("ev1") == std::string::npos;
    }
    check(redacted, "stream telemetry carries no parameter value or event");

    // open() again after the attempts ran out starts a new session.
    h.script(scripted_link({text(R"(0{"sid":"s"})"), text("40/ns,")}));
    check(h.transport->open(subscription()) == SocketIoOpenStatus::STARTED, "re-open: STARTED");
    const auto again = h.frames(4);
    check(!again.empty() && again.front().kind == SocketIoFrameKind::CONNECTED &&
              again.back().kind == SocketIoFrameKind::DISCONNECTED,
          "re-opened session connects");
    h.transport->close();
}

void test_socketio_root_namespace()
{
    SocketIoHarness h{milliseconds{5000}, 1, 16};
    auto link = scripted_link({text(R"(0{"sid":"s"})"), text(R"(40{"sid":"t"})"),
                               text(R"(42["ev1",1])")});
    h.script(link);
    check(h.transport->open(subscription("/")) == SocketIoOpenStatus::STARTED, "root namespace open");
    const auto frames = h.frames(4);
    check(kinds(frames) == std::vector<SocketIoFrameKind>{SocketIoFrameKind::CONNECTED,
                                                          SocketIoFrameKind::EVENT,
                                                          SocketIoFrameKind::DISCONNECTED,
                                                          SocketIoFrameKind::DISCONNECTED},
          "root namespace session");
    std::lock_guard lock{link->mutex};
    check(link->sent == std::vector<std::string>{"40"}, "root namespace connect packet");
}

void test_socketio_refusals()
{
    SocketIoHarness h{milliseconds{5000}, 1, 16};
    std::vector<SocketIoSubscription> bad;
    bad.push_back(subscription("ns"));
    bad.push_back(subscription("/n s"));
    SocketIoSubscription no_events = subscription();
    no_events.events.clear();
    bad.push_back(no_events);
    SocketIoSubscription quote = subscription();
    quote.events.push_back("e\"v");
    bad.push_back(quote);
    SocketIoSubscription empty_event = subscription();
    empty_event.events.push_back("");
    bad.push_back(empty_event);
    SocketIoSubscription bad_param = subscription();
    bad_param.parameters.push_back(SocketIoParameter{"bad name", "v"});
    bad.push_back(bad_param);
    SocketIoSubscription bad_value = subscription();
    bad_value.parameters.push_back(SocketIoParameter{"p", "line\nbreak"});
    bad.push_back(bad_value);
    for (const auto& s : bad) {
        check(h.transport->open(s) == SocketIoOpenStatus::NOT_STARTED,
              "invalid subscription: NOT_STARTED");
    }
    check(h.connects() == 0 && !h.transport->poll(), "nothing left the process; no frame");

    // A stream endpoint whose scheme is not wss is refused by open() too.
    StreamConfig https = test_stream_config(milliseconds{5000}, 1, 16);
    https.uri.scheme = Scheme::HTTPS;
    auto connector = std::make_shared<ConnectorState>();
    auto t = WinWebSocketIoTransport::create_with(https, std::make_unique<FakeConnector>(connector),
                                                  std::make_unique<ZeroRandom>());
    check(t && t->open(subscription()) == SocketIoOpenStatus::NOT_STARTED && connector->connects == 0,
          "non-wss endpoint: NOT_STARTED");

    // Already open: a second open() is refused.
    h.script(scripted_link({text(R"(0{"sid":"s"})"), text("40/ns,")}, false));
    check(h.transport->open(subscription()) == SocketIoOpenStatus::STARTED, "first open");
    check(h.transport->open(subscription()) == SocketIoOpenStatus::NOT_STARTED,
          "second open while running: NOT_STARTED");
    h.transport->close();

    // Production create(): range checks at start-up.
    StreamConfig out_of_range = test_stream_config(milliseconds{50}, 1, 16);
    auto created = WinWebSocketIoTransport::create(out_of_range);
    check(std::holds_alternative<StartupError>(created) &&
              std::get<StartupError>(created).kind == StartupErrorKind::INVALID_CONFIGURATION,
          "out-of-range stream limits refused at start-up");
}

void test_socketio_protocol_violations()
{
    const std::vector<std::pair<std::vector<ScriptedMessage>, std::size_t>> cases = {
        {{binary("0{}")}, 0},
        {{text("0{}"), text(R"(44/ns,{"message":"denied"})")}, 0},
        {{text("0{}"), text(R"(42/ns,["ev1",1])")}, 0},
        {{text("0{}"), text("40/ns,"), text(R"(42/ns,["ev1",1)")}, 1},
        {{text("0{}"), text("40/ns,"), text("41/ns,")}, 1},
        {{text("0{}"), text("40/ns,"), text("1")}, 1},
        {{text("0{}"), text("40/ns,"), text(R"(45/ns,1-["ev1",{"_placeholder":true}])")}, 1},
        {{text("x")}, 0},
        {{text("0{}"), text("0{}")}, 0},
    };
    int index = 0;
    for (const auto& [messages, connected] : cases) {
        SocketIoHarness h{milliseconds{5000}, 1, 16};
        h.script(scripted_link(messages, false));
        check(h.transport->open(subscription()) == SocketIoOpenStatus::STARTED, "open");
        const auto frames = h.frames(connected + 2);
        std::vector<SocketIoFrameKind> expected(connected, SocketIoFrameKind::CONNECTED);
        expected.push_back(SocketIoFrameKind::DISCONNECTED);
        expected.push_back(SocketIoFrameKind::DISCONNECTED);
        check(kinds(frames) == expected,
              "protocol violation drops the connection: case " + std::to_string(index));
        h.transport->close();
        ++index;
    }
}

// ---------------------------------------------------------------------------
// Engine.IO v3 and binary events (LIVE-TR-008)
// ---------------------------------------------------------------------------

// Shaped like the XTS market-data stream measured on 2026-10-06: Engine.IO
// v3, the root namespace, a "joined" text event, and binary events whose
// names are a JSON integer and a string. Every name and byte is synthetic.
SocketIoSubscription md_subscription(std::string ns = "/")
{
    return SocketIoSubscription{std::move(ns),
                                {"1105", "bin-ev"},
                                {SocketIoParameter{"token", "synthetic.token"},
                                 SocketIoParameter{"userID", "SYNTH01"}}};
}

constexpr SocketIoOptions v3_binary{EngineIoVersion::V3, true};
constexpr SocketIoOptions v4_binary{EngineIoVersion::V4, true};

struct OptionsHarness {
    std::shared_ptr<ConnectorState> connector = std::make_shared<ConnectorState>();
    std::unique_ptr<WinWebSocketIoTransport> transport;

    OptionsHarness(SocketIoOptions options, milliseconds keepalive, std::uint32_t attempts)
    {
        transport = WinWebSocketIoTransport::create_with(
            test_stream_config(keepalive, attempts, 64), options,
            std::make_unique<FakeConnector>(connector), std::make_unique<ZeroRandom>());
    }

    void script(std::shared_ptr<LinkState> link)
    {
        std::lock_guard lock{connector->mutex};
        connector->script.push_back(std::move(link));
    }

    std::vector<SocketIoFrame> frames(std::size_t n)
    {
        return collect<WinWebSocketIoTransport, SocketIoFrame>(*transport, n);
    }
};

std::string v3_open(std::string_view interval = "20000")
{
    return R"(0{"sid":"s","upgrades":[],"pingInterval":)" + std::string{interval} +
           R"(,"pingTimeout":60000})";
}

// An Engine.IO v3 binary message: the message-type byte, then the bytes.
ScriptedMessage v3_attachment(std::string_view bytes)
{
    std::string m{"\x04", 1};
    m.append(bytes);
    return binary(std::move(m));
}

std::vector<std::uint8_t> bytes_of(std::string_view s)
{
    return {s.begin(), s.end()};
}

void test_socketio_engine_io_v3_binary()
{
    OptionsHarness h{v3_binary, milliseconds{5000}, 1};
    check(h.transport != nullptr, "v3 binary transport created");
    if (!h.transport) {
        return;
    }
    const std::string packet{"\x01\x51\x04\x00\xff", 5};
    auto link = scripted_link({
        text(v3_open()),
        text("40"),
        text(R"(42["joined","{\"type\":\"success\"}"])"),
        text(R"(451-[1105,{"_placeholder":true,"num":0}])"),
        v3_attachment(packet),
        text(R"(452-["bin-ev",{"_placeholder":true,"num":0},{"_placeholder":true,"num":1}])"),
        v3_attachment("ab"),
        v3_attachment(""),
        text(R"(451-["other",{"_placeholder":true,"num":0}])"),
        v3_attachment("unread"),
        text(R"(42[1105,{"t":1}])"),
        text("3"),
        text("6"),
    });
    h.script(link);
    check(h.transport->open(md_subscription()) == SocketIoOpenStatus::STARTED, "v3 open: STARTED");
    const auto frames = h.frames(7);
    check(kinds(frames) == std::vector<SocketIoFrameKind>{SocketIoFrameKind::CONNECTED,
                                                          SocketIoFrameKind::EVENT,
                                                          SocketIoFrameKind::EVENT,
                                                          SocketIoFrameKind::EVENT,
                                                          SocketIoFrameKind::HEARTBEAT,
                                                          SocketIoFrameKind::DISCONNECTED,
                                                          SocketIoFrameKind::DISCONNECTED},
          "v3: connected, subscribed events only, pong as heartbeat, one DISCONNECTED per attempt");
    if (frames.size() == 7) {
        check(frames[1].event_name == "1105" &&
                  frames[1].payload == R"({"_placeholder":true,"num":0})" &&
                  frames[1].attachments == std::vector<std::vector<std::uint8_t>>{bytes_of(packet)},
              "numeric event name as decimal text; attachment without the 0x04 prefix");
        check(frames[2].event_name == "bin-ev" && frames[2].attachments.size() == 2 &&
                  frames[2].attachments[0] == bytes_of("ab") && frames[2].attachments[1].empty(),
              "two attachments, in order (an empty one kept)");
        check(frames[3].event_name == "1105" && frames[3].payload == R"({"t":1})" &&
                  frames[3].attachments.empty(),
              "an unsubscribed binary event's attachments are consumed unread");
    }
    {
        std::lock_guard lock{link->mutex};
        check(link->sent.empty(), "v3 root namespace: no connect packet (the server connects)");
    }
    std::lock_guard lock{h.connector->mutex};
    check(!h.connector->targets.empty() &&
              h.connector->targets.front() ==
                  "/feed?v=4&token=synthetic.token&userID=SYNTH01&EIO=3&transport=websocket",
          "target: Engine.IO v3");
}

void test_socketio_engine_io_v3_namespace_and_ping()
{
    {
        OptionsHarness h{v3_binary, milliseconds{5000}, 1};
        auto link = scripted_link({text(v3_open()), text("40/md,"),
                                   text(R"(451-/other,["bin-ev",{"_placeholder":true}])"),
                                   v3_attachment("zz"), text(R"(42/md,["bin-ev",2])")});
        h.script(link);
        check(h.transport->open(md_subscription("/md")) == SocketIoOpenStatus::STARTED, "v3 /md open");
        const auto frames = h.frames(4);
        check(kinds(frames) == std::vector<SocketIoFrameKind>{SocketIoFrameKind::CONNECTED,
                                                              SocketIoFrameKind::EVENT,
                                                              SocketIoFrameKind::DISCONNECTED,
                                                              SocketIoFrameKind::DISCONNECTED},
              "v3 namespace: another namespace's binary event and attachment skipped");
        if (frames.size() == 4) {
            check(frames[1].payload == "2" && frames[1].attachments.empty(), "own event delivered");
        }
        std::lock_guard lock{link->mutex};
        check(link->sent == std::vector<std::string>{"40/md,"}, "v3: namespace connect sent");
    }
    {
        // The client pings every pingInterval of the open packet.
        OptionsHarness h{v3_binary, milliseconds{5000}, 1};
        auto link = scripted_link({text(v3_open("100")), text("40")}, false);
        h.script(link);
        check(h.transport->open(md_subscription()) == SocketIoOpenStatus::STARTED, "v3 ping open");
        check(kinds(h.frames(1)) == std::vector<SocketIoFrameKind>{SocketIoFrameKind::CONNECTED},
              "v3 ping: connected");
        std::this_thread::sleep_for(milliseconds{450});
        const std::uint64_t pings = h.transport->client_pings();
        h.transport->close();
        check(pings >= 2 && pings <= 6, "v3: client pings at the server's interval (" +
                                            std::to_string(pings) + ")");
        std::lock_guard lock{link->mutex};
        bool only_pings = !link->sent.empty();
        for (const std::string& s : link->sent) {
            only_pings = only_pings && s == "2";
        }
        check(only_pings, "v3: the client sent pings only");
    }
    {
        // Engine.IO v4 never sends a client ping.
        OptionsHarness h{v4_binary, milliseconds{5000}, 1};
        auto link = scripted_link({text(v3_open("100")), text("40")}, false);
        h.script(link);
        check(h.transport->open(md_subscription()) == SocketIoOpenStatus::STARTED, "v4 open");
        check(kinds(h.frames(1)) == std::vector<SocketIoFrameKind>{SocketIoFrameKind::CONNECTED},
              "v4: connected");
        std::this_thread::sleep_for(milliseconds{250});
        const std::uint64_t pings = h.transport->client_pings();
        h.transport->close();
        check(pings == 0, "v4: no client ping");
        std::lock_guard lock{link->mutex};
        check(link->sent == std::vector<std::string>{"40"}, "v4: root connect only");
    }
}

void test_socketio_v4_binary()
{
    OptionsHarness h{v4_binary, milliseconds{5000}, 1};
    auto link = scripted_link({text(R"(0{"sid":"s"})"), text("40"),
                               text(R"(451-["bin-ev",{"_placeholder":true,"num":0}])"),
                               binary(std::string{"\x04raw", 4})});
    h.script(link);
    check(h.transport->open(md_subscription()) == SocketIoOpenStatus::STARTED, "v4 binary open");
    const auto frames = h.frames(4);
    check(kinds(frames) == std::vector<SocketIoFrameKind>{SocketIoFrameKind::CONNECTED,
                                                          SocketIoFrameKind::EVENT,
                                                          SocketIoFrameKind::DISCONNECTED,
                                                          SocketIoFrameKind::DISCONNECTED},
          "v4 binary event");
    if (frames.size() == 4) {
        check(frames[1].attachments ==
                  std::vector<std::vector<std::uint8_t>>{bytes_of(std::string{"\x04raw", 4})},
              "v4: the attachment is delivered as received (no prefix stripped)");
    }
}

void test_socketio_binary_violations()
{
    const std::string open = v3_open();
    const std::string event = R"(451-["bin-ev",{"_placeholder":true}])";
    const std::vector<std::pair<std::vector<ScriptedMessage>, std::size_t>> cases = {
        // Open packet without, or with an out-of-range, ping interval.
        {{text(R"(0{"sid":"s"})")}, 0},
        {{text(v3_open("50"))}, 0},
        {{text(v3_open("120001"))}, 0},
        {{text(v3_open("2.5e4"))}, 0},
        {{text(R"(0{"sid":"s","pingInterval":100,"pingInterval":200})")}, 0},
        // Attachments: missing prefix, text while pending, binary without an event.
        {{text(open), text("40"), text(event), binary("no-prefix")}, 1},
        {{text(open), text("40"), text(event), text("2")}, 1},
        {{text(open), text("40"), binary(std::string{"\x04x", 2})}, 1},
        // Attachment counts: missing, zero, too many, no dash.
        {{text(open), text("40"), text(R"(45-["bin-ev",{}])")}, 1},
        {{text(open), text("40"), text(R"(450-["bin-ev",{}])")}, 1},
        {{text(open), text("40"), text(R"(4517-["bin-ev",{}])")}, 1},
        {{text(open), text("40"), text(R"(451["bin-ev",{}])")}, 1},
        // Numeric names: a leading zero, a fraction, a sign, too long.
        {{text(open), text("40"), text(R"(42[01105,1])")}, 1},
        {{text(open), text("40"), text(R"(42[1105.5,1])")}, 1},
        {{text(open), text("40"), text(R"(42[-1105,1])")}, 1},
        {{text(open), text("40"), text(R"(42[12345678901,1])")}, 1},
        // A binary event before the connection is acknowledged.
        {{text(open), text(event), v3_attachment("a")}, 0},
    };
    int index = 0;
    for (const auto& [messages, connected] : cases) {
        OptionsHarness h{v3_binary, milliseconds{5000}, 1};
        h.script(scripted_link(messages, false));
        check(h.transport->open(md_subscription()) == SocketIoOpenStatus::STARTED, "open");
        const auto frames = h.frames(connected + 2);
        std::vector<SocketIoFrameKind> expected(connected, SocketIoFrameKind::CONNECTED);
        expected.push_back(SocketIoFrameKind::DISCONNECTED);
        expected.push_back(SocketIoFrameKind::DISCONNECTED);
        check(kinds(frames) == expected,
              "binary protocol violation drops the connection: case " + std::to_string(index));
        h.transport->close();
        ++index;
    }

    // Without binary_events (the default, as before LIVE-TR-008), a numeric
    // name and a binary event still drop the connection.
    for (const auto& messages : std::vector<std::vector<ScriptedMessage>>{
             {text(R"(0{"sid":"s"})"), text("40"), text(R"(42[1105,1])")},
             {text(R"(0{"sid":"s"})"), text("40"), text(event), v3_attachment("a")}}) {
        SocketIoHarness h{milliseconds{5000}, 1, 16};
        h.script(scripted_link(messages, false));
        check(h.transport->open(md_subscription()) == SocketIoOpenStatus::STARTED, "default open");
        check(kinds(h.frames(3)) == std::vector<SocketIoFrameKind>{SocketIoFrameKind::CONNECTED,
                                                                   SocketIoFrameKind::DISCONNECTED,
                                                                   SocketIoFrameKind::DISCONNECTED},
              "default options: numeric names and binary events fail closed");
        h.transport->close();
    }
    // An Engine.IO version outside the enum is refused by both factories.
    auto connector = std::make_shared<ConnectorState>();
    check(WinWebSocketIoTransport::create_with(
              test_stream_config(milliseconds{5000}, 1, 16),
              SocketIoOptions{static_cast<EngineIoVersion>(5), true},
              std::make_unique<FakeConnector>(connector), std::make_unique<ZeroRandom>()) == nullptr,
          "unknown Engine.IO version refused (create_with)");
    auto created = WinWebSocketIoTransport::create(test_stream_config(milliseconds{5000}, 1, 256),
                                                   SocketIoOptions{static_cast<EngineIoVersion>(2)});
    check(std::holds_alternative<StartupError>(created), "unknown Engine.IO version refused (create)");
    check(to_string(EngineIoVersion::V3) == "V3" && to_string(EngineIoVersion::V4) == "V4" &&
              to_string(static_cast<EngineIoVersion>(9)) == "INVALID",
          "Engine.IO version names");
}

void test_socketio_keepalive_and_close()
{
    {
        SocketIoHarness h{milliseconds{60}, 1, 16};
        auto link = scripted_link({text(R"(0{"sid":"s"})"), text("40/ns,")}, false);
        h.script(link);
        const auto start = std::chrono::steady_clock::now();
        check(h.transport->open(subscription()) == SocketIoOpenStatus::STARTED, "open");
        const auto frames = h.frames(3);
        const auto elapsed = std::chrono::steady_clock::now() - start;
        check(kinds(frames) == std::vector<SocketIoFrameKind>{SocketIoFrameKind::CONNECTED,
                                                              SocketIoFrameKind::DISCONNECTED,
                                                              SocketIoFrameKind::DISCONNECTED},
              "missing keep-alive within the window: connection lost");
        check(elapsed >= milliseconds{60}, "not before the keep-alive window");
        std::lock_guard lock{link->mutex};
        check(link->aborted, "silent link aborted by the watchdog");
    }
    {
        SocketIoHarness h{milliseconds{5000}, 5, 16};
        auto link = scripted_link({text(R"(0{"sid":"s"})"), text("40/ns,")}, false);
        h.script(link);
        check(h.transport->open(subscription()) == SocketIoOpenStatus::STARTED, "open");
        check(kinds(h.frames(1)) == std::vector<SocketIoFrameKind>{SocketIoFrameKind::CONNECTED},
              "connected");
        h.transport->close();
        check(kinds(h.frames(1)) == std::vector<SocketIoFrameKind>{SocketIoFrameKind::DISCONNECTED},
              "close(): DISCONNECTED follows");
        check(stays_quiet(*h.transport) && h.connects() == 1, "close(): no reconnect");
    }
}

void test_socketio_queue_full()
{
    SocketIoHarness h{milliseconds{5000}, 1, 2};
    auto link = scripted_link({text(R"(0{"sid":"s"})"), text("40/ns,"), text(R"(42/ns,["ev1",1])"),
                               text(R"(42/ns,["ev1",2])"), text(R"(42/ns,["ev1",3])")},
                              false);
    h.script(link);
    check(h.transport->open(subscription()) == SocketIoOpenStatus::STARTED, "open");
    std::this_thread::sleep_for(milliseconds{100});  // Let the queue fill before polling.
    const auto frames = h.frames(4);
    check(kinds(frames) == std::vector<SocketIoFrameKind>{SocketIoFrameKind::CONNECTED,
                                                          SocketIoFrameKind::EVENT,
                                                          SocketIoFrameKind::DISCONNECTED,
                                                          SocketIoFrameKind::DISCONNECTED},
          "a full queue closes the connection and reports DISCONNECTED");
    std::lock_guard lock{link->mutex};
    check(link->aborted, "the overflowing connection is dropped");
}

// ---------------------------------------------------------------------------
// DhanHQ feed
// ---------------------------------------------------------------------------

DhanVocabulary synthetic_vocabulary(SecurityIdFormat format = SecurityIdFormat::STRING)
{
    auto loaded = load_dhan_vocabulary(lt_test::synthetic_dhan_source());
    DhanVocabulary v = std::get<DhanVocabulary>(std::move(loaded));
    v.security_id_format = format;
    return v;
}

WinDhanFeedTransport::Credentials synthetic_credentials()
{
    return WinDhanFeedTransport::Credentials{std::move(*Credential::create("SYNTH01")),
                                             std::move(*Credential::create("synthetic.feed+value"))};
}

DhanFeedSubscription three_instruments(DhanFeedMode mode = DhanFeedMode::TICKER)
{
    return DhanFeedSubscription{mode, {{1, 101}, {2, 202}, {1, 303}}};
}

void test_dhan_encoding()
{
    DhanFeedProtocol protocol{synthetic_vocabulary()};
    const auto messages = protocol.encode(three_instruments());
    check(messages &&
              *messages == std::vector<std::string>{
                               R"({"rc":11,"n":2,"list":[{"seg":"SEG_A","sid":"101"},{"seg":"SEG_B","sid":"202"}]})",
                               R"({"rc":11,"n":1,"list":[{"seg":"SEG_A","sid":"303"}]})"},
          "subscription encoded from the injected vocabulary, in batches");

    DhanFeedProtocol numeric{synthetic_vocabulary(SecurityIdFormat::NUMBER)};
    const auto full = numeric.encode(DhanFeedSubscription{DhanFeedMode::FULL, {{2, 7}}});
    check(full && *full == std::vector<std::string>{R"({"rc":13,"n":1,"list":[{"seg":"SEG_B","sid":7}]})"},
          "numeric security id, full mode code");

    check(!protocol.encode(DhanFeedSubscription{DhanFeedMode::QUOTE, {}}), "no instrument refused");
    check(!protocol.encode(DhanFeedSubscription{DhanFeedMode::QUOTE, {{9, 1}}}),
          "unknown segment refused");
    check(!protocol.encode(DhanFeedSubscription{DhanFeedMode::QUOTE, {{1, -1}}}),
          "negative security id refused");
    check(!protocol.encode(DhanFeedSubscription{static_cast<DhanFeedMode>(7), {{1, 1}}}),
          "unknown mode refused");
}

struct DhanHarness {
    std::shared_ptr<ConnectorState> connector = std::make_shared<ConnectorState>();
    CollectingSink sink;
    std::unique_ptr<WinDhanFeedTransport> transport;

    DhanHarness(milliseconds keepalive, std::uint32_t attempts, std::uint32_t queue)
    {
        transport = WinDhanFeedTransport::create_with(
            test_stream_config(keepalive, attempts, queue), synthetic_vocabulary(),
            synthetic_credentials(), std::make_unique<FakeConnector>(connector),
            std::make_unique<ZeroRandom>(), &sink);
    }

    void script(std::shared_ptr<LinkState> link)
    {
        std::lock_guard lock{connector->mutex};
        connector->script.push_back(std::move(link));
    }

    std::vector<DhanFeedFrame> frames(std::size_t n)
    {
        return collect<WinDhanFeedTransport, DhanFeedFrame>(*transport, n);
    }
};

void test_dhan_session()
{
    DhanHarness h{milliseconds{5000}, 1, 16};
    check(h.transport != nullptr, "feed transport created with a fake connector");
    if (!h.transport) {
        return;
    }
    const std::string packet{"\x01\x02\x00\xff", 4};
    auto link = scripted_link({binary(packet), binary(std::string{"\x08", 1})});
    h.script(link);
    check(h.transport->open(three_instruments()) == DhanFeedOpenStatus::STARTED, "open: STARTED");
    const auto frames = h.frames(5);
    std::vector<DhanFeedFrameKind> got;
    for (const auto& f : frames) {
        got.push_back(f.kind);
    }
    check(got == std::vector<DhanFeedFrameKind>{DhanFeedFrameKind::CONNECTED,
                                                DhanFeedFrameKind::PACKET,
                                                DhanFeedFrameKind::PACKET,
                                                DhanFeedFrameKind::DISCONNECTED,
                                                DhanFeedFrameKind::DISCONNECTED},
          "connected, packets, one DISCONNECTED per attempt");
    if (frames.size() == 5) {
        check(frames[1].payload == std::vector<std::uint8_t>{0x01, 0x02, 0x00, 0xff},
              "packet delivered byte for byte");
    }
    {
        std::lock_guard lock{link->mutex};
        DhanFeedProtocol protocol{synthetic_vocabulary()};
        check(link->sent == *protocol.encode(three_instruments()),
              "subscription messages sent on connect");
    }
    {
        std::lock_guard lock{h.connector->mutex};
        check(h.connector->targets.front() == "/feed?v=4&tk=synthetic.feed%2Bvalue&cid=SYNTH01",
              "authentication in the injected query parameters, percent-encoded");
    }
    bool redacted = true;
    for (const std::string& line : h.sink.lines()) {
        redacted = redacted && line.find("synthetic") == std::string::npos &&
                   line.find("SYNTH01") == std::string::npos;
    }
    check(redacted, "feed telemetry carries no credential");
}

void test_dhan_refusals()
{
    DhanHarness h{milliseconds{5000}, 1, 16};
    for (const DhanFeedSubscription& s :
         {DhanFeedSubscription{DhanFeedMode::TICKER, {}},
          DhanFeedSubscription{DhanFeedMode::TICKER, {{9, 1}}},
          DhanFeedSubscription{DhanFeedMode::TICKER, {{1, -5}}}}) {
        check(h.transport->open(s) == DhanFeedOpenStatus::NOT_STARTED,
              "invalid feed subscription: NOT_STARTED");
    }
    {
        std::lock_guard lock{h.connector->mutex};
        check(h.connector->connects == 0, "nothing left the process");
    }

    StreamConfig https = test_stream_config(milliseconds{5000}, 1, 16);
    https.uri.scheme = Scheme::HTTPS;
    auto connector = std::make_shared<ConnectorState>();
    auto t = WinDhanFeedTransport::create_with(https, synthetic_vocabulary(), synthetic_credentials(),
                                               std::make_unique<FakeConnector>(connector),
                                               std::make_unique<ZeroRandom>());
    check(t && t->open(three_instruments()) == DhanFeedOpenStatus::NOT_STARTED &&
              connector->connects == 0,
          "non-wss feed endpoint: NOT_STARTED");

    // A text message is not part of the feed: fail closed.
    DhanHarness text_case{milliseconds{5000}, 1, 16};
    text_case.script(scripted_link({text("{}")}, false));
    check(text_case.transport->open(three_instruments()) == DhanFeedOpenStatus::STARTED, "open");
    const auto frames = text_case.frames(3);
    check(frames.size() == 3 && frames[0].kind == DhanFeedFrameKind::CONNECTED &&
              frames[1].kind == DhanFeedFrameKind::DISCONNECTED &&
              frames[2].kind == DhanFeedFrameKind::DISCONNECTED,
          "text message drops the feed connection");
    text_case.transport->close();

    auto created = WinDhanFeedTransport::create(test_stream_config(milliseconds{50}, 1, 16),
                                                synthetic_vocabulary(), synthetic_credentials());
    check(std::holds_alternative<StartupError>(created) &&
              std::get<StartupError>(created).kind == StartupErrorKind::INVALID_CONFIGURATION,
          "out-of-range feed limits refused at start-up");
}

}  // namespace

int main()
{
    test_check_request();
    test_rest_transport_refusals();
    test_request_slot();
    test_socketio_session();
    test_socketio_root_namespace();
    test_socketio_refusals();
    test_socketio_protocol_violations();
    test_socketio_keepalive_and_close();
    test_socketio_queue_full();
    test_socketio_engine_io_v3_binary();
    test_socketio_engine_io_v3_namespace_and_ping();
    test_socketio_v4_binary();
    test_socketio_binary_violations();
    test_dhan_encoding();
    test_dhan_session();
    test_dhan_refusals();
    return lt_test::finish("test_transports");
}
