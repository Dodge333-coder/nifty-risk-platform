// Tests for the offline Symphony XTS v2 Socket.IO translation layer
// (TPLAT-062; ADR-0004 E1-E3, E5, E6): configuration checks; the subscription
// value; connection signals (frames before a connection, disconnect,
// heartbeat silence at the timeout and one nanosecond past it, unannounced
// reconnect, invalid frame kinds) as stream gaps; order status events (New,
// Rejected, Cancelled, and Expired translated; PendingNew, PendingCancel,
// PartiallyFilled, and Filled informational); trade events (partial and full
// fills from cumulative versus order quantity; the venue fill identifier
// passed through byte for byte, never truncated or made up); fail-closed
// parsing (malformed or non-strict JSON, unknown events and statuses, foreign
// orders, missing fields, wrong types, inexact or out-of-range numbers,
// inconsistent trades); event identity (producer, consecutive sequences,
// exhaustion); clock regression; session token opacity; an end-to-end flow
// through an in-memory mock transport; the UNCONFIRMED wire citations
// (well-formed and covering every mapped status); venue order identifiers as
// JSON integers and as strings, the three venue-time forms and their
// refusals, venue times beside emitted events, and the fill-lag report
// (TPLAT-087; change log 1.160-1.162); and source scans (no network, host
// names, endpoint paths, ambient time, I/O, threads, randomness, or assert; no
// string literal in the translator source; no link to the REST layer).
// Self-contained and offline; no external test framework.
//
// Usage: xts_socketio_translator_test <repository root>
// The repository root is used only to read the translator sources. Time comes
// only from a ManualClock; no test opens a socket or resolves a name; every
// host is an RFC 2606 reserved name and every namespace, event name,
// identifier, and token is synthetic. No value is a confirmed venue behaviour.
// The test writes no files. Checks are runtime code and are unaffected by
// NDEBUG (ADR-0002 decision 7).

#include <trading_platform/adapters/socketio_transport_port.hpp>
#include <trading_platform/adapters/xts_socketio_translator.hpp>
#include <trading_platform/domain/clock.hpp>
#include <trading_platform/domain/contracts.hpp>
#include <trading_platform/domain/primitives.hpp>

#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <limits>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace ad = trading_platform::adapters;
namespace d = trading_platform::domain;

namespace {

using E = ad::XtsSocketIoError;
using F = ad::SocketIoFrameKind;
using O = ad::FrameOutcome;
using T = d::OrderEventType;

// ---------------------------------------------------------------------------
// Compile-time properties
// ---------------------------------------------------------------------------

// Reported numeric values never move.
static_assert(static_cast<int>(E::CONFIG_NAMESPACE_INVALID) == 0);
static_assert(static_cast<int>(E::NOT_CONNECTED) == 6);
static_assert(static_cast<int>(E::HEARTBEAT_TIMEOUT) == 8);
static_assert(static_cast<int>(E::FOREIGN_ORDER) == 20);
static_assert(static_cast<int>(E::CONTRACT_REJECTED) == 25);
static_assert(static_cast<int>(E::CONFIG_CLOCK_OFFSET_INVALID) == 26);
static_assert(ad::xts_socketio_error_count == 27);
static_assert(static_cast<int>(ad::FillLagVerdict::OK) == 0 &&
              static_cast<int>(ad::FillLagVerdict::WARN) == 1 &&
              static_cast<int>(ad::FillLagVerdict::BREACH) == 2 &&
              static_cast<int>(ad::FillLagVerdict::CLOCK_SKEW) == 3 &&
              static_cast<int>(ad::FillLagVerdict::NO_VENUE_TIME) == 4);
static_assert(ad::fill_lag_verdict_count == 5);
static_assert(static_cast<int>(F::CONNECTED) == 0 && static_cast<int>(F::EVENT) == 1 &&
              static_cast<int>(F::HEARTBEAT) == 2 && static_cast<int>(F::DISCONNECTED) == 3);
static_assert(static_cast<int>(O::ORDER_EVENT) == 0 && static_cast<int>(O::NO_EVENT) == 1 &&
              static_cast<int>(O::OUTCOME_UNKNOWN) == 2 &&
              static_cast<int>(O::GAP_RECONCILIATION_REQUIRED) == 3);
static_assert(static_cast<int>(ad::SocketIoOpenStatus::STARTED) == 0 &&
              static_cast<int>(ad::SocketIoOpenStatus::NOT_STARTED) == 1);
static_assert(static_cast<int>(ad::SignalType::GAP_RECONCILIATION_REQUIRED) == 0);

template <typename Enum, typename Count> constexpr bool all_named(Count count)
{
    for (Count v = 0; v < count; ++v) {
        if (ad::to_string(static_cast<Enum>(v)) == "INVALID") {
            return false;
        }
    }
    return ad::to_string(static_cast<Enum>(count)) == "INVALID";
}
static_assert(all_named<E>(ad::xts_socketio_error_count));
static_assert(all_named<F>(ad::socketio_frame_kind_count));
static_assert(all_named<O>(ad::frame_outcome_count));
static_assert(all_named<ad::SocketIoOpenStatus>(ad::socketio_open_status_count));
static_assert(all_named<ad::SignalType>(ad::signal_type_count));
static_assert(all_named<ad::FillLagVerdict>(ad::fill_lag_verdict_count));

// The venue-time parser and the fill-lag report cannot throw; thresholds
// come only from the factory.
static_assert(noexcept(ad::parse_xts_venue_time(std::declval<std::string_view>(),
                                                std::declval<d::Duration>())));
static_assert(noexcept(ad::assess_fill_lag(std::declval<std::optional<d::Timestamp>>(),
                                           std::declval<d::Timestamp>(),
                                           std::declval<const ad::FillLagThresholds&>())));
static_assert(noexcept(
    std::declval<ad::FillLagSummary&>().add(std::declval<const ad::FillLagAssessment&>())));
static_assert(!std::is_default_constructible_v<ad::FillLagThresholds>);

// The transport is an abstract, polled port whose members cannot throw.
static_assert(std::is_abstract_v<ad::SocketIoTransportPort>);
static_assert(noexcept(std::declval<ad::SocketIoTransportPort&>().open(
    std::declval<const ad::SocketIoSubscription&>())));
static_assert(noexcept(std::declval<ad::SocketIoTransportPort&>().poll()));
static_assert(noexcept(std::declval<ad::SocketIoTransportPort&>().close()));
static_assert(std::is_same_v<decltype(std::declval<ad::SocketIoTransportPort&>().poll()),
                             std::optional<ad::SocketIoFrame>>);

// Every translator entry point is noexcept (failures are values).
static_assert(noexcept(ad::XtsSocketIoTranslator::create(std::declval<ad::XtsSocketIoConfig>(),
                                                         std::declval<const d::Clock&>())));
static_assert(noexcept(std::declval<const ad::XtsSocketIoTranslator&>().subscription(
    std::declval<const ad::XtsSocketIoSessionToken&>())));
static_assert(noexcept(std::declval<ad::XtsSocketIoTranslator&>().translate(
    std::declval<const ad::SocketIoFrame&>())));
static_assert(noexcept(std::declval<ad::XtsSocketIoTranslator&>().check_liveness()));

// The session token is opaque: no default construction, no accessor, no
// comparison, no conversion to text, and no stream output (ADR-0004 E5).
template <typename V>
concept readable = requires(const V& t) { t.value_; };
template <typename V>
concept comparable = requires(const V& a, const V& b) { a == b; };
template <typename V>
concept streamable = requires(std::ostream& os, const V& t) { os << t; };
template <typename V>
concept stringable = requires(const V& t) { std::string{t}; };
template <typename V>
concept viewable = requires(const V& t) { t.view(); };

template <typename V> constexpr bool opaque()
{
    return !std::is_default_constructible_v<V> && !readable<V> && !comparable<V> &&
           !streamable<V> && !stringable<V> && !viewable<V> &&
           !std::is_convertible_v<V, std::string> && !std::is_convertible_v<V, std::string_view> &&
           !std::is_constructible_v<V, std::string> && !std::is_constructible_v<V, const char*>;
}
static_assert(opaque<ad::XtsSocketIoSessionToken>());

// No construction of a translator without the factory.
static_assert(!std::is_default_constructible_v<ad::XtsSocketIoTranslator>);

// ---------------------------------------------------------------------------
// Minimal test harness
// ---------------------------------------------------------------------------

int g_failures = 0;
int g_checks = 0;

void check(bool condition, std::string_view description)
{
    ++g_checks;
    if (!condition) {
        ++g_failures;
        std::fprintf(stderr, "FAIL: %.*s\n", static_cast<int>(description.size()),
                     description.data());
    }
}

std::string read_text(const std::filesystem::path& file)
{
    std::ifstream in(file, std::ios::binary);
    check(static_cast<bool>(in), "open " + file.string());
    std::ostringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
}

std::string describe(const ad::FrameTranslation& t)
{
    std::string out{ad::to_string(t.outcome)};
    if (t.fault) {
        out += " fault " + std::string{ad::to_string(*t.fault)};
    }
    if (t.signal) {
        out += " signal " + std::string{ad::to_string(t.signal->reason)};
    }
    return out;
}

// ---------------------------------------------------------------------------
// Fixtures (synthetic data only; RFC 2606 reserved host in the mock transport)
// ---------------------------------------------------------------------------

constexpr std::int64_t base_ns = 1'700'000'000'000'000'000;
constexpr std::int64_t heartbeat_ns = 5'000'000'000;
constexpr std::uint64_t first_sequence = 100;
constexpr std::uint64_t producer = 7;
constexpr std::int64_t second_ns = 1'000'000'000;
constexpr std::int64_t ist_offset_ns = 19'800 * second_ns;

const std::string order_event_name = "synthetic-order-event";
const std::string trade_event_name = "synthetic-trade-event";
const std::string token_text = "<synthetic-session-token>";

d::Timestamp t_at(std::int64_t offset) { return d::Timestamp{base_ns + offset}; }

ad::XtsSocketIoConfig make_config()
{
    return ad::XtsSocketIoConfig{"/synthetic-interactive",  order_event_name,
                                 trade_event_name,          "TP",
                                 d::ProducerId{producer},   d::SequenceNumber{first_sequence},
                                 d::Duration{heartbeat_ns}, 64 * 1024,
                                 d::Duration{ist_offset_ns}};
}

ad::XtsSocketIoTranslator make_translator(const d::Clock& clock,
                                          ad::XtsSocketIoConfig config = make_config())
{
    auto t = ad::XtsSocketIoTranslator::create(std::move(config), clock);
    if (!t.has_value()) {
        check(false, "fixture translator created");
        std::abort();
    }
    return t.value();
}

ad::XtsSocketIoSessionToken session_token()
{
    return *ad::XtsSocketIoSessionToken::create(token_text);
}

ad::SocketIoFrame connected() { return ad::SocketIoFrame{F::CONNECTED, {}, {}}; }
ad::SocketIoFrame heartbeat() { return ad::SocketIoFrame{F::HEARTBEAT, {}, {}}; }
ad::SocketIoFrame disconnected() { return ad::SocketIoFrame{F::DISCONNECTED, {}, {}}; }
ad::SocketIoFrame event(std::string name, std::string payload)
{
    return ad::SocketIoFrame{F::EVENT, std::move(name), std::move(payload)};
}

// A JSON object from (name, JSON value text) members, in order.
using Members = std::vector<std::pair<std::string, std::string>>;

std::string object(const Members& members)
{
    std::string out = "{";
    for (std::size_t i = 0; i < members.size(); ++i) {
        if (i != 0) {
            out += ",";
        }
        out += "\"" + members[i].first + "\":" + members[i].second;
    }
    return out + "}";
}

Members without(Members members, std::string_view name)
{
    std::erase_if(members, [&](const auto& m) { return m.first == name; });
    return members;
}

Members with(Members members, const std::string& name, const std::string& value)
{
    for (auto& m : members) {
        if (m.first == name) {
            m.second = value;
            return members;
        }
    }
    members.emplace_back(name, value);
    return members;
}

Members order_members(std::string status, std::string identifier = "\"TP7\"")
{
    return {{"AppOrderID", "555"},
            {"OrderUniqueIdentifier", std::move(identifier)},
            {"OrderStatus", "\"" + std::move(status) + "\""}};
}

Members trade_members(std::string last, std::string cumulative, std::string ordered,
                      std::string fill_id = "\"EX-0001\"")
{
    return {{"AppOrderID", "555"},
            {"OrderUniqueIdentifier", "\"TP7\""},
            {"ExecutionID", std::move(fill_id)},
            {"LastTradedQuantity", std::move(last)},
            {"LastTradedPrice", "\"101.25\""},
            {"CumulativeQuantity", std::move(cumulative)},
            {"OrderQuantity", std::move(ordered)}};
}

ad::SocketIoFrame order_frame(const Members& m) { return event(order_event_name, object(m)); }
ad::SocketIoFrame trade_frame(const Members& m) { return event(trade_event_name, object(m)); }

// A translator whose stream is open at t_at(0).
struct Open {
    d::ManualClock clock{t_at(0)};
    ad::XtsSocketIoTranslator t = make_translator(clock);

    Open()
    {
        const auto r = t.translate(connected());
        check(r.outcome == O::NO_EVENT && t.connected(), "fixture stream opened");
    }
};

void expect_gap(const ad::FrameTranslation& got, E reason, std::string_view what)
{
    const bool ok = got.outcome == O::GAP_RECONCILIATION_REQUIRED && got.signal &&
                    got.signal->type == ad::SignalType::GAP_RECONCILIATION_REQUIRED &&
                    got.signal->reason == reason && !got.event && !got.fault;
    check(ok, std::string{what} + ": expected gap " + std::string{ad::to_string(reason)} +
                  ", got " + describe(got));
}

void expect_unknown(const ad::FrameTranslation& got, std::uint64_t order, E fault,
                    std::string_view what)
{
    const bool ok = got.outcome == O::OUTCOME_UNKNOWN && got.fault == fault && !got.event &&
                    !got.signal && got.client_order_id == d::OrderId{order};
    check(ok, std::string{what} + ": expected OUTCOME_UNKNOWN " +
                  std::string{ad::to_string(fault)} + ", got " + describe(got));
}

void expect_no_event(const ad::FrameTranslation& got, std::string_view what)
{
    check(got.outcome == O::NO_EVENT && !got.event && !got.fault && !got.signal,
          std::string{what} + ": expected NO_EVENT, got " + describe(got));
}

d::ExternalOrderId ext(std::string_view s) { return *d::ExternalOrderId::create(s); }

// ---------------------------------------------------------------------------
// Configuration
// ---------------------------------------------------------------------------

void expect_config_error(ad::XtsSocketIoConfig c, E want, std::string_view what)
{
    d::ManualClock clock{t_at(0)};
    const auto t = ad::XtsSocketIoTranslator::create(std::move(c), clock);
    check(!t.has_value() && t.error() == want,
          std::string{"config: "} + std::string{what} + " is " + std::string{ad::to_string(want)});
}

void expect_config_ok(ad::XtsSocketIoConfig c, std::string_view what)
{
    d::ManualClock clock{t_at(0)};
    check(ad::XtsSocketIoTranslator::create(std::move(c), clock).has_value(),
          std::string{"config: "} + std::string{what} + " accepted");
}

void test_config()
{
    expect_config_ok(make_config(), "fixture");

    auto c = make_config();
    c.namespace_name.clear();
    expect_config_error(c, E::CONFIG_NAMESPACE_INVALID, "empty namespace");
    c = make_config();
    c.namespace_name = "/with space";
    expect_config_error(c, E::CONFIG_NAMESPACE_INVALID, "namespace with a space");
    c = make_config();
    c.namespace_name = std::string(ad::max_socketio_name_size, 'n');
    expect_config_ok(c, "namespace at the size limit");
    c.namespace_name.push_back('n');
    expect_config_error(c, E::CONFIG_NAMESPACE_INVALID, "namespace above the size limit");
    c = make_config();
    c.namespace_name = std::string{"/x"} + '\x7f';
    expect_config_error(c, E::CONFIG_NAMESPACE_INVALID, "namespace with DEL");

    c = make_config();
    c.order_event.clear();
    expect_config_error(c, E::CONFIG_EVENT_NAME_INVALID, "empty order event");
    c = make_config();
    c.trade_event = "trade event";
    expect_config_error(c, E::CONFIG_EVENT_NAME_INVALID, "trade event with a space");
    c = make_config();
    c.trade_event = c.order_event;
    expect_config_error(c, E::CONFIG_EVENT_NAME_INVALID, "equal event names");
    c = make_config();
    c.order_event = std::string(ad::max_socketio_name_size + 1, 'o');
    expect_config_error(c, E::CONFIG_EVENT_NAME_INVALID, "order event above the size limit");

    c = make_config();
    c.order_identifier_prefix.clear();
    expect_config_error(c, E::CONFIG_PREFIX_INVALID, "empty prefix");
    c.order_identifier_prefix = "T-P";
    expect_config_error(c, E::CONFIG_PREFIX_INVALID, "prefix with '-'");
    c.order_identifier_prefix = std::string(ad::max_socketio_prefix_size, 'P');
    expect_config_ok(c, "prefix at the size limit");
    c.order_identifier_prefix.push_back('P');
    expect_config_error(c, E::CONFIG_PREFIX_INVALID, "prefix above the size limit");

    c = make_config();
    c.producer = d::ProducerId{0};
    expect_config_error(c, E::CONFIG_IDENTITY_INVALID, "producer 0");
    c = make_config();
    c.first_sequence = d::SequenceNumber{0};
    expect_config_error(c, E::CONFIG_IDENTITY_INVALID, "first sequence 0");

    c = make_config();
    c.heartbeat_timeout = d::Duration{0};
    expect_config_error(c, E::CONFIG_HEARTBEAT_INVALID, "heartbeat timeout 0");
    c.heartbeat_timeout = d::Duration{-1};
    expect_config_error(c, E::CONFIG_HEARTBEAT_INVALID, "negative heartbeat timeout");
    c.heartbeat_timeout = d::Duration{1};
    expect_config_ok(c, "heartbeat timeout 1 ns");

    c = make_config();
    c.max_payload_bytes = 0;
    expect_config_error(c, E::CONFIG_PAYLOAD_LIMIT_INVALID, "payload limit 0");
    c.max_payload_bytes = ad::max_socketio_payload_limit + 1;
    expect_config_error(c, E::CONFIG_PAYLOAD_LIMIT_INVALID, "payload limit above the maximum");
    c.max_payload_bytes = ad::max_socketio_payload_limit;
    expect_config_ok(c, "payload limit at the maximum");
    c.max_payload_bytes = 1;
    expect_config_ok(c, "payload limit 1");

    // The venue clock offset is required and at most 14 hours either way
    // (TPLAT-087).
    c = make_config();
    c.venue_clock_offset.reset();
    expect_config_error(c, E::CONFIG_CLOCK_OFFSET_INVALID, "no venue clock offset");
    c.venue_clock_offset = d::Duration{ad::max_venue_clock_offset_ns + 1};
    expect_config_error(c, E::CONFIG_CLOCK_OFFSET_INVALID, "offset above 14 hours");
    c.venue_clock_offset = d::Duration{-ad::max_venue_clock_offset_ns - 1};
    expect_config_error(c, E::CONFIG_CLOCK_OFFSET_INVALID, "offset below -14 hours");
    c.venue_clock_offset = d::Duration{ad::max_venue_clock_offset_ns};
    expect_config_ok(c, "offset of 14 hours");
    c.venue_clock_offset = d::Duration{-ad::max_venue_clock_offset_ns};
    expect_config_ok(c, "offset of -14 hours");
    c.venue_clock_offset = d::Duration{0};
    expect_config_ok(c, "offset 0 (UTC)");
    check(ad::max_venue_clock_offset_ns == 50'400 * second_ns, "config: offset limit is 14 hours");
}

// ---------------------------------------------------------------------------
// Subscription and session token (ADR-0004 E5)
// ---------------------------------------------------------------------------

void test_subscription_and_token()
{
    // An auto-stepping clock: any reading would move it.
    d::ManualClock clock = *d::ManualClock::with_auto_step(t_at(0), d::Duration{1});
    const auto t = make_translator(clock);
    const auto s = t.subscription(session_token());
    check(s.has_value(), "subscription: built");
    if (s.has_value()) {
        const ad::SocketIoSubscription& v = s.value();
        check(v.namespace_name == "/synthetic-interactive", "subscription: injected namespace");
        check(v.events == std::vector<std::string>{order_event_name, trade_event_name},
              "subscription: the two injected event names, order first");
        check(v.parameters.size() == 1 && v.parameters[0].name == "token" &&
                  v.parameters[0].value == token_text,
              "subscription: the session token is the token parameter, unchanged");
    }
    check(!t.connected(), "subscription: building it does not open the stream");
    check(clock.peek() == t_at(0), "subscription: no clock read");

    // Token creation: printable non-space ASCII, 1..max_size.
    check(!ad::XtsSocketIoSessionToken::create("").has_value(), "token: empty refused");
    check(!ad::XtsSocketIoSessionToken::create("a b").has_value(), "token: space refused");
    check(!ad::XtsSocketIoSessionToken::create(std::string{"a"} + '\n').has_value(),
          "token: control character refused");
    check(!ad::XtsSocketIoSessionToken::create(std::string{"a"} + '\x80').has_value(),
          "token: non-ASCII refused");
    check(
        ad::XtsSocketIoSessionToken::create(std::string(ad::XtsSocketIoSessionToken::max_size, 'k'))
            .has_value(),
        "token: max_size accepted");
    check(!ad::XtsSocketIoSessionToken::create(
               std::string(ad::XtsSocketIoSessionToken::max_size + 1, 'k'))
               .has_value(),
          "token: above max_size refused");

    // A copied and a moved token still fill the subscription.
    auto original = session_token();
    const auto copy = original;
    const auto moved = std::move(original);
    const auto from_copy = t.subscription(copy);
    const auto from_moved = t.subscription(moved);
    check(from_copy.has_value() && from_copy.value().parameters[0].value == token_text &&
              from_moved.has_value() && from_moved.value().parameters[0].value == token_text,
          "token: copies and moves keep the value");

    // No error name can carry a token: errors are enum values whose names are
    // fixed upper-case words.
    for (std::uint8_t v = 0; v < ad::xts_socketio_error_count; ++v) {
        const std::string_view name = ad::to_string(static_cast<E>(v));
        check(name.find(token_text) == std::string_view::npos && !name.empty(),
              "token: error name " + std::string{name} + " carries no token");
    }

    // A frame that carries the token text (for example echoed back by a
    // venue) yields no text in the translation.
    Open o;
    const auto r =
        o.t.translate(order_frame(with(order_members("New"), "Echo", "\"" + token_text + "\"")));
    check(r.outcome == O::ORDER_EVENT && r.event && r.event->external_order_id() == ext("555") &&
              !r.event->venue_fill_id(),
          "token: an echoed token is ignored and not copied anywhere");

    // A failed translator builds no subscription.
    Open f;
    f.clock.set_time(t_at(-1));
    (void)f.t.check_liveness();
    const auto refused = f.t.subscription(session_token());
    check(!refused.has_value() && refused.error() == E::TRANSLATOR_FAILED,
          "subscription: refused once the translator has failed");
}

// ---------------------------------------------------------------------------
// Connection signals (broker-adapter spec section 4.2)
// ---------------------------------------------------------------------------

void test_connection_signals()
{
    {
        d::ManualClock clock{t_at(0)};
        auto t = make_translator(clock);
        expect_gap(t.translate(order_frame(order_members("New"))), E::NOT_CONNECTED,
                   "signal: an event before any connection");
        expect_gap(t.translate(heartbeat()), E::NOT_CONNECTED,
                   "signal: a heartbeat before any connection");
        expect_gap(t.check_liveness(), E::NOT_CONNECTED, "signal: liveness before a connection");
        expect_gap(t.translate(disconnected()), E::DISCONNECTED,
                   "signal: a disconnect before any connection");
        const auto opened = t.translate(connected());
        expect_no_event(opened, "signal: the first connection");
        check(opened.observed_at == t_at(0) && t.connected(), "signal: the stream is open");
    }
    {
        // Heartbeat deadline: silence of exactly the timeout is alive; one
        // nanosecond more is a gap.
        Open o;
        o.clock.set_time(t_at(heartbeat_ns));
        expect_no_event(o.t.check_liveness(), "signal: liveness at the timeout");
        expect_no_event(o.t.translate(heartbeat()), "signal: a heartbeat at the timeout");
        o.clock.set_time(t_at(2 * heartbeat_ns));
        expect_no_event(o.t.check_liveness(), "signal: a heartbeat restarts the deadline");
        o.clock.set_time(t_at(2 * heartbeat_ns + 1));
        expect_gap(o.t.check_liveness(), E::HEARTBEAT_TIMEOUT,
                   "signal: liveness 1 ns past the timeout");
        check(!o.t.connected(), "signal: a timeout closes the stream");
        expect_gap(o.t.translate(order_frame(order_members("New"))), E::NOT_CONNECTED,
                   "signal: no event is translated after a timeout");
        expect_gap(o.t.translate(heartbeat()), E::NOT_CONNECTED,
                   "signal: a late heartbeat does not reopen the stream");
        expect_no_event(o.t.translate(connected()), "signal: a new connection reopens it");
        check(o.t.translate(order_frame(order_members("New"))).outcome == O::ORDER_EVENT,
              "signal: events translate again after the new connection");
    }
    {
        // A frame arriving after the deadline is not translated.
        Open o;
        o.clock.set_time(t_at(heartbeat_ns + 1));
        expect_gap(o.t.translate(order_frame(order_members("New"))), E::HEARTBEAT_TIMEOUT,
                   "signal: an event 1 ns past the deadline");
        check(!o.t.connected(), "signal: and the stream is closed");
    }
    {
        // Any event refreshes the deadline, like a heartbeat.
        Open o;
        o.clock.set_time(t_at(heartbeat_ns));
        check(o.t.translate(order_frame(order_members("PendingNew"))).outcome == O::NO_EVENT,
              "signal: an informational event at the timeout");
        // An event that fails closed for its order, one timeout later: alive
        // only because the informational event restarted the deadline.
        o.clock.set_time(t_at(2 * heartbeat_ns));
        expect_unknown(o.t.translate(order_frame(order_members("Replaced"))), 7, E::STATUS_UNKNOWN,
                       "signal: an event restarts the deadline");
        o.clock.set_time(t_at(3 * heartbeat_ns));
        expect_no_event(o.t.check_liveness(), "signal: an unreadable event also restarts it");
        o.clock.set_time(t_at(3 * heartbeat_ns + 1));
        expect_gap(o.t.check_liveness(), E::HEARTBEAT_TIMEOUT,
                   "signal: a liveness check does not restart the deadline");
    }
    {
        // Disconnect.
        Open o;
        o.clock.set_time(t_at(10));
        const auto lost = o.t.translate(disconnected());
        expect_gap(lost, E::DISCONNECTED, "signal: disconnect");
        check(lost.observed_at == t_at(10) && !o.t.connected(),
              "signal: disconnect is observed and closes the stream");
        expect_gap(o.t.translate(heartbeat()), E::NOT_CONNECTED,
                   "signal: heartbeat after a disconnect");
        expect_gap(o.t.check_liveness(), E::NOT_CONNECTED, "signal: liveness after a disconnect");
        expect_no_event(o.t.translate(connected()), "signal: reconnect after a reported loss");
    }
    {
        // Unannounced reconnect: a gap, and the new connection is open.
        Open o;
        o.clock.set_time(t_at(20));
        expect_gap(o.t.translate(connected()), E::RECONNECTED,
                   "signal: CONNECTED on an open stream");
        check(o.t.connected(), "signal: the new connection is open");
        o.clock.set_time(t_at(20 + heartbeat_ns));
        expect_no_event(o.t.check_liveness(), "signal: its deadline starts at the reconnect");
        check(o.t.translate(order_frame(order_members("New"))).outcome == O::ORDER_EVENT,
              "signal: events translate on the new connection");
    }
    {
        // A frame kind outside the enumeration.
        Open o;
        expect_gap(o.t.translate(ad::SocketIoFrame{static_cast<F>(ad::socketio_frame_kind_count),
                                                   order_event_name, object(order_members("New"))}),
                   E::FRAME_KIND_INVALID, "signal: invalid frame kind");
        check(!o.t.connected(), "signal: an invalid frame kind closes the stream");
    }
    {
        // A clock that cannot express the silence fails closed as a timeout.
        d::ManualClock clock{d::Timestamp{std::numeric_limits<std::int64_t>::min()}};
        auto t = make_translator(clock);
        expect_no_event(t.translate(connected()), "signal: connected at the earliest time");
        clock.set_time(d::Timestamp{std::numeric_limits<std::int64_t>::max()});
        expect_gap(t.check_liveness(), E::HEARTBEAT_TIMEOUT,
                   "signal: an interval that overflows is a timeout");
    }
}

// ---------------------------------------------------------------------------
// Order status events (TPLAT-062 Gate 0 B4)
// ---------------------------------------------------------------------------

void test_order_events()
{
    struct Case {
        const char* status;
        bool emits;
        T type;
    };
    const Case cases[] = {
        {"New", true, T::ACK},
        {"Rejected", true, T::REJECT},
        {"Cancelled", true, T::CANCEL_CONFIRMED},
        {"Expired", true, T::EXPIRY},
        {"PendingNew", false, T::ACK},
        {"PendingCancel", false, T::ACK},
        {"PartiallyFilled", false, T::ACK},
        {"Filled", false, T::ACK},
    };
    check(std::size(cases) == ad::xts_stream_status_count, "order: every status is a case");
    for (const Case& c : cases) {
        Open o;
        o.clock.set_time(t_at(42));
        const auto r = o.t.translate(order_frame(order_members(c.status)));
        const std::string what = std::string{"order: "} + c.status;
        if (!c.emits) {
            expect_no_event(r, what + " is informational");
            check(r.client_order_id == d::OrderId{7} && r.observed_at == t_at(42),
                  what + " names its order");
            continue;
        }
        check(r.outcome == O::ORDER_EVENT && r.event && !r.fault && !r.signal &&
                  r.client_order_id == d::OrderId{7} && r.observed_at == t_at(42),
              what + " is an order event");
        if (!r.event) {
            continue;
        }
        const d::OrderEvent& e = *r.event;
        check(e.type() == c.type,
              what + " maps to event type " + std::to_string(static_cast<int>(c.type)));
        check(e.client_order_id() == d::OrderId{7} && e.external_order_id() == ext("555"),
              what + " carries the client and venue order IDs");
        check(e.fill_quantity().is_zero() && !e.fill_price() && !e.venue_fill_id(),
              what + " carries no fill fields");
        check(e.event_time() == t_at(42) && e.header().produced_at() == t_at(42),
              what + " is timed by the injected clock");
        check(e.header().producer() == d::ProducerId{producer} &&
                  e.header().sequence() == d::SequenceNumber{first_sequence} &&
                  e.header().id() == d::ContractId{first_sequence},
              what + " has the configured identity");
    }

    // The status table agrees with the cases above.
    for (const ad::XtsStreamStatusMapping& m : ad::xts_stream_statuses) {
        bool found = false;
        for (const Case& c : cases) {
            if (m.wire == c.status) {
                found = true;
                check(m.emits_event == c.emits && (!c.emits || m.event == c.type),
                      "order: table row " + std::string{m.wire});
            }
        }
        check(found, "order: table row " + std::string{m.wire} + " is tested");
    }

    // An unreadable venue time changes nothing in the event (TPLAT-087): the
    // event time stays the clock's, and the time is counted, not carried.
    {
        Open o;
        o.clock.set_time(t_at(9));
        const auto r = o.t.translate(
            order_frame(with(order_members("New"), "ExchangeTransactTime", "\"01-01-1980\"")));
        check(r.event && r.event->event_time() == t_at(9) && !r.exchange_time &&
                  !r.last_execution_time,
              "order: unreadable venue time ignored");
        check(o.t.venue_time_counts() == ad::VenueTimeCounts{0, 0, 1},
              "order: unreadable venue time counted");
    }

    // Unknown statuses fail closed for the order.
    for (const char* status : {"Replaced", "new", "NEW", "", " New", "New ", "Trigger Pending",
                               "CancelRejected", "PendingReplace", "Modified"}) {
        Open o;
        expect_unknown(o.t.translate(order_frame(order_members(status))), 7, E::STATUS_UNKNOWN,
                       std::string{"order: unknown status '"} + status + "'");
    }

    // Field faults after the order is named are OUTCOME_UNKNOWN for it.
    const Members base = order_members("New");
    const std::pair<Members, E> faults[] = {
        {without(base, "OrderStatus"), E::FIELD_MISSING},
        {with(base, "OrderStatus", "1"), E::FIELD_TYPE_MISMATCH},
        {with(base, "OrderStatus", "null"), E::FIELD_TYPE_MISMATCH},
        {without(base, "AppOrderID"), E::FIELD_MISSING},
        {with(base, "AppOrderID", "true"), E::FIELD_TYPE_MISMATCH},
        {with(base, "AppOrderID", "null"), E::FIELD_TYPE_MISMATCH},
        {with(base, "AppOrderID", "[555]"), E::FIELD_TYPE_MISMATCH},
        {with(base, "AppOrderID", "{}"), E::FIELD_TYPE_MISMATCH},
        {with(base, "AppOrderID", "0"), E::FIELD_VALUE_INVALID},
        {with(base, "AppOrderID", "-5"), E::FIELD_VALUE_INVALID},
        {with(base, "AppOrderID", "5.0"), E::FIELD_VALUE_INVALID},
        {with(base, "AppOrderID", "5e2"), E::FIELD_VALUE_INVALID},
        {with(base, "AppOrderID", "18446744073709551616"), E::FIELD_VALUE_INVALID},
        // The string form (change log 1.160; TPLAT-087): canonical decimal
        // digits only.
        {with(base, "AppOrderID", "\"\""), E::FIELD_VALUE_INVALID},
        {with(base, "AppOrderID", "\"0\""), E::FIELD_VALUE_INVALID},
        {with(base, "AppOrderID", "\"00\""), E::FIELD_VALUE_INVALID},
        {with(base, "AppOrderID", "\"0555\""), E::FIELD_VALUE_INVALID},
        {with(base, "AppOrderID", "\"-5\""), E::FIELD_VALUE_INVALID},
        {with(base, "AppOrderID", "\"+5\""), E::FIELD_VALUE_INVALID},
        {with(base, "AppOrderID", "\" 555\""), E::FIELD_VALUE_INVALID},
        {with(base, "AppOrderID", "\"555 \""), E::FIELD_VALUE_INVALID},
        {with(base, "AppOrderID", "\"5.0\""), E::FIELD_VALUE_INVALID},
        {with(base, "AppOrderID", "\"5e2\""), E::FIELD_VALUE_INVALID},
        {with(base, "AppOrderID", "\"55a\""), E::FIELD_VALUE_INVALID},
        {with(base, "AppOrderID", "\"0x22B\""), E::FIELD_VALUE_INVALID},
        {with(base, "AppOrderID", "\"\\u0035\\u0035\\u0035\\u0000\""), E::FIELD_VALUE_INVALID},
        {with(base, "AppOrderID", "\"18446744073709551616\""), E::FIELD_VALUE_INVALID},
        {with(base, "AppOrderID", "\"184467440737095516150\""), E::FIELD_VALUE_INVALID},
        {with(base, "AppOrderID", "\"\\u0661\""), E::FIELD_VALUE_INVALID},
    };
    for (const auto& [members, fault] : faults) {
        Open o;
        expect_unknown(o.t.translate(order_frame(members)), 7, fault,
                       "order: field fault " + object(members));
    }
    {
        Open o;
        const auto r = o.t.translate(order_frame(with(base, "AppOrderID", "18446744073709551615")));
        check(r.event && r.event->external_order_id() == ext("18446744073709551615"),
              "order: the largest venue order ID");
    }
    // Both forms of one venue order ID give the same canonical text and the
    // same event (TPLAT-087).
    for (const auto& [json, want] : std::initializer_list<std::pair<const char*, const char*>>{
             {"\"555\"", "555"},
             {"\"1\"", "1"},
             {"\"18001251480000037744\"", "18001251480000037744"},
             {"\"18446744073709551615\"", "18446744073709551615"},
             {"\"\\u0035\\u0035\\u0035\"", "555"},
         }) {
        Open o;
        const auto r = o.t.translate(order_frame(with(base, "AppOrderID", json)));
        check(r.outcome == O::ORDER_EVENT && r.event && r.event->external_order_id() == ext(want),
              std::string{"order: string venue order ID "} + json);
    }
    {
        Open a;
        Open b;
        a.clock.set_time(t_at(5));
        b.clock.set_time(t_at(5));
        const auto from_number = a.t.translate(order_frame(with(base, "AppOrderID", "1210926889")));
        const auto from_string =
            b.t.translate(order_frame(with(base, "AppOrderID", "\"1210926889\"")));
        check(from_number.event && from_number == from_string,
              "order: integer and string venue order IDs translate identically");
    }

    // Until the order is named, a fault is a stream gap.
    const std::pair<Members, E> unnamed[] = {
        {without(base, "OrderUniqueIdentifier"), E::FIELD_MISSING},
        {with(base, "OrderUniqueIdentifier", "7"), E::FIELD_TYPE_MISMATCH},
        {with(base, "OrderUniqueIdentifier", "\"TP\""), E::FOREIGN_ORDER},
        {with(base, "OrderUniqueIdentifier", "\"TP0\""), E::FOREIGN_ORDER},
        {with(base, "OrderUniqueIdentifier", "\"TP07\""), E::FOREIGN_ORDER},
        {with(base, "OrderUniqueIdentifier", "\"tp7\""), E::FOREIGN_ORDER},
        {with(base, "OrderUniqueIdentifier", "\"7\""), E::FOREIGN_ORDER},
        {with(base, "OrderUniqueIdentifier", "\"XTP7\""), E::FOREIGN_ORDER},
        {with(base, "OrderUniqueIdentifier", "\"TP7a\""), E::FOREIGN_ORDER},
        {with(base, "OrderUniqueIdentifier", "\"TP-7\""), E::FOREIGN_ORDER},
        {with(base, "OrderUniqueIdentifier", "\"TP18446744073709551616\""), E::FOREIGN_ORDER},
        {with(base, "OrderUniqueIdentifier", "\"TP184467440737095516150\""), E::FOREIGN_ORDER},
        {with(base, "OrderUniqueIdentifier", "\"MANUAL-ORDER-1\""), E::FOREIGN_ORDER},
    };
    for (const auto& [members, reason] : unnamed) {
        Open o;
        expect_gap(o.t.translate(order_frame(members)), reason,
                   "order: unnamed " + object(members));
        check(!o.t.connected(), "order: a gap closes the stream");
    }
    {
        Open o;
        const auto r = o.t.translate(
            order_frame(with(base, "OrderUniqueIdentifier", "\"TP18446744073709551615\"")));
        check(r.event && r.client_order_id == d::OrderId{18446744073709551615u},
              "order: the largest client order ID");
    }

    // Informational frames do not use an event identity.
    {
        Open o;
        (void)o.t.translate(order_frame(order_members("PendingNew")));
        (void)o.t.translate(order_frame(order_members("Replaced")));
        const auto r = o.t.translate(order_frame(order_members("New")));
        check(r.event && r.event->header().sequence() == d::SequenceNumber{first_sequence},
              "order: no identity used by frames without an event");
        const auto r2 = o.t.translate(order_frame(order_members("Cancelled")));
        check(r2.event && r2.event->header().sequence() == d::SequenceNumber{first_sequence + 1} &&
                  r2.event->header().id() == d::ContractId{first_sequence + 1},
              "order: consecutive identities");
    }
}

// ---------------------------------------------------------------------------
// Trade events (TPLAT-062 Gate 0 B4; ADR-0004 E6)
// ---------------------------------------------------------------------------

void test_trade_events()
{
    {
        Open o;
        o.clock.set_time(t_at(77));
        const auto r = o.t.translate(trade_frame(trade_members("10", "40", "100")));
        check(r.outcome == O::ORDER_EVENT && r.event && r.client_order_id == d::OrderId{7},
              "trade: a partial fill is an order event");
        if (r.event) {
            const d::OrderEvent& e = *r.event;
            check(e.type() == T::PARTIAL_FILL, "trade: cumulative below order is PARTIAL_FILL");
            check(e.fill_quantity() == d::Quantity{10}, "trade: the fill quantity is this fill's");
            check(e.fill_price() == d::Price::parse("101.25"), "trade: the fill price");
            check(e.venue_fill_id() && e.venue_fill_id()->view() == "EX-0001",
                  "trade: the venue fill ID");
            check(e.external_order_id() == ext("555") && e.client_order_id() == d::OrderId{7},
                  "trade: the order IDs");
            check(e.event_time() == t_at(77) && e.header().produced_at() == t_at(77),
                  "trade: timed by the injected clock");
        }
    }
    {
        Open o;
        const auto r = o.t.translate(trade_frame(trade_members("60", "100", "100")));
        check(r.event && r.event->type() == T::FULL_FILL &&
                  r.event->fill_quantity() == d::Quantity{60},
              "trade: cumulative equal to order is FULL_FILL with this fill's quantity");
    }
    {
        Open o;
        const auto r = o.t.translate(trade_frame(trade_members("100", "100", "100")));
        check(r.event && r.event->type() == T::FULL_FILL, "trade: one complete fill");
        const auto r1 = o.t.translate(trade_frame(trade_members("1", "1", "100")));
        check(r1.event && r1.event->type() == T::PARTIAL_FILL, "trade: smallest partial fill");
        const auto r99 = o.t.translate(trade_frame(trade_members("1", "99", "100")));
        check(r99.event && r99.event->type() == T::PARTIAL_FILL,
              "trade: one unit short is partial");
    }

    // The venue fill identifier passes through byte for byte (ADR-0004 E6).
    const std::pair<std::string, std::string> ids[] = {
        {"\"EX-0001\"", "EX-0001"},
        {"\"000123\"", "000123"},
        {"\"a/b:c|d~e!\"", "a/b:c|d~e!"},
        {"\"\\u0041BC\"", "ABC"},
        {"\"" + std::string(d::VenueFillId::capacity, 'z') + "\"",
         std::string(d::VenueFillId::capacity, 'z')},
    };
    for (const auto& [json, want] : ids) {
        Open o;
        const auto r = o.t.translate(trade_frame(trade_members("10", "40", "100", json)));
        check(r.event && r.event->venue_fill_id() && r.event->venue_fill_id()->view() == want,
              "trade: fill ID " + json + " passed through unchanged");
    }
    {
        // The same fill ID twice yields two events with that ID: dropping the
        // duplicate is orchestration's job (ADR-0003 D2), never guessed here.
        Open o;
        const auto a = o.t.translate(trade_frame(trade_members("10", "40", "100")));
        const auto b = o.t.translate(trade_frame(trade_members("10", "40", "100")));
        check(a.event && b.event && a.event->venue_fill_id() == b.event->venue_fill_id() &&
                  b.event->header().sequence() == d::SequenceNumber{first_sequence + 1},
              "trade: a redelivered fill keeps its ID and gets a new event identity");
    }

    // Faults after the order is named are OUTCOME_UNKNOWN for it; nothing is
    // truncated, rounded, or made up.
    const Members base = trade_members("10", "40", "100");
    const std::pair<Members, E> faults[] = {
        {without(base, "ExecutionID"), E::FIELD_MISSING},
        {with(base, "ExecutionID", "12345"), E::FIELD_TYPE_MISMATCH},
        {with(base, "ExecutionID", "null"), E::FIELD_TYPE_MISMATCH},
        {with(base, "ExecutionID", "\"\""), E::FILL_ID_INVALID},
        {with(base, "ExecutionID", "\"EX 1\""), E::FILL_ID_INVALID},
        {with(base, "ExecutionID", "\"EX\\t1\""), E::FILL_ID_INVALID},
        {with(base, "ExecutionID", "\"EX\\u00e91\""), E::FILL_ID_INVALID},
        {with(base, "ExecutionID", "\"" + std::string(d::VenueFillId::capacity + 1, 'z') + "\""),
         E::FILL_ID_INVALID},
        {without(base, "LastTradedQuantity"), E::FIELD_MISSING},
        {with(base, "LastTradedQuantity", "\"10\""), E::FIELD_TYPE_MISMATCH},
        {with(base, "LastTradedQuantity", "-10"), E::FIELD_VALUE_INVALID},
        {with(base, "LastTradedQuantity", "10.5"), E::FIELD_VALUE_INVALID},
        {with(base, "LastTradedQuantity", "1e1"), E::FIELD_VALUE_INVALID},
        {with(base, "LastTradedQuantity", "9223372036854775808"), E::FIELD_VALUE_INVALID},
        {without(base, "LastTradedPrice"), E::FIELD_MISSING},
        {with(base, "LastTradedPrice", "true"), E::FIELD_TYPE_MISMATCH},
        {with(base, "LastTradedPrice", "\"0\""), E::FIELD_VALUE_INVALID},
        {with(base, "LastTradedPrice", "0"), E::FIELD_VALUE_INVALID},
        {with(base, "LastTradedPrice", "-1.5"), E::FIELD_VALUE_INVALID},
        {with(base, "LastTradedPrice", "101.12345"), E::FIELD_VALUE_INVALID},
        {with(base, "LastTradedPrice", "1.0125e2"), E::FIELD_VALUE_INVALID},
        {with(base, "LastTradedPrice", "\"abc\""), E::FIELD_VALUE_INVALID},
        {without(base, "CumulativeQuantity"), E::FIELD_MISSING},
        {with(base, "CumulativeQuantity", "\"40\""), E::FIELD_TYPE_MISMATCH},
        {without(base, "OrderQuantity"), E::FIELD_MISSING},
        {with(base, "OrderQuantity", "[]"), E::FIELD_TYPE_MISMATCH},
        {without(base, "AppOrderID"), E::FIELD_MISSING},
        {with(base, "LastTradedQuantity", "0"), E::TRADE_INCONSISTENT},
        {with(base, "OrderQuantity", "0"), E::TRADE_INCONSISTENT},
        {with(base, "CumulativeQuantity", "9"), E::TRADE_INCONSISTENT},
        {with(base, "CumulativeQuantity", "0"), E::TRADE_INCONSISTENT},
        {with(base, "CumulativeQuantity", "101"), E::TRADE_INCONSISTENT},
        {with(with(base, "LastTradedQuantity", "101"), "CumulativeQuantity", "101"),
         E::TRADE_INCONSISTENT},
    };
    for (const auto& [members, fault] : faults) {
        Open o;
        expect_unknown(o.t.translate(trade_frame(members)), 7, fault,
                       "trade: fault " + object(members));
        check(o.t.connected(), "trade: a fault for one order leaves the stream open");
    }
    {
        // Boundaries that are valid.
        Open o;
        const auto price_number =
            o.t.translate(trade_frame(with(base, "LastTradedPrice", "0.0001")));
        check(price_number.event && price_number.event->fill_price() == d::Price::from_units(1),
              "trade: the smallest price as a number");
        const auto equal = o.t.translate(trade_frame(with(base, "CumulativeQuantity", "10")));
        check(equal.event && equal.event->type() == T::PARTIAL_FILL,
              "trade: cumulative equal to this fill");
    }

    // A trade for an order this platform did not send is a gap.
    {
        Open o;
        expect_gap(o.t.translate(trade_frame(with(base, "OrderUniqueIdentifier", "\"OTHER9\""))),
                   E::FOREIGN_ORDER, "trade: foreign order");
        Open o2;
        expect_gap(o2.t.translate(trade_frame(without(base, "OrderUniqueIdentifier"))),
                   E::FIELD_MISSING, "trade: no order identifier");
    }
    {
        // An order status member on a trade event is not read, and a trade
        // member on an order event is not read.
        Open o;
        const auto r = o.t.translate(trade_frame(with(base, "OrderStatus", "\"Rejected\"")));
        check(r.event && r.event->type() == T::PARTIAL_FILL, "trade: status member ignored");
        const auto r2 =
            o.t.translate(order_frame(with(order_members("New"), "ExecutionID", "\"EX-9\"")));
        check(r2.event && r2.event->type() == T::ACK && !r2.event->venue_fill_id(),
              "order: fill members ignored on an order event");
    }
}

// ---------------------------------------------------------------------------
// Venue times (TPLAT-087; change log 1.160-1.162 sections 1.2 and 1.6)
// ---------------------------------------------------------------------------

// Expected values were computed independently (Python datetime, UTC).
constexpr std::int64_t new_form_ns = 1'767'597'675'736'000'000;  // 2026-01-05T07:21:15.736Z
constexpr std::int64_t new_form_whole_ns = 1'767'597'675'000'000'000;
constexpr std::int64_t old_form_ns = 1'748'422'132'000'000'000;  // 2025-05-28T08:48:52Z

std::optional<d::Timestamp> ist(std::string_view text)
{
    return ad::parse_xts_venue_time(text, d::Duration{ist_offset_ns});
}

void test_venue_time_parser()
{
    const d::Duration utc{0};

    // The three accepted forms.
    check(ist("05-01-2026 12:51:15.736") == d::Timestamp{new_form_ns},
          "venue time: new form keeps milliseconds");
    check(ist("05-01-2026 12:51:15.000") == d::Timestamp{new_form_whole_ns},
          "venue time: new form, whole second");
    check(ist("2025-05-28T14:18:52") == d::Timestamp{old_form_ns}, "venue time: old local form");
    check(ist("2025-05-28T14:18:52+05:30") == d::Timestamp{old_form_ns},
          "venue time: old form with offset");
    check(ad::parse_xts_venue_time("2025-05-28T14:18:52+05:30", utc) == d::Timestamp{old_form_ns},
          "venue time: a written offset replaces the injected one");
    check(ad::parse_xts_venue_time("2025-05-28T08:48:52", utc) == d::Timestamp{old_form_ns},
          "venue time: the injected offset applies to a local form");
    check(ist("2025-05-28T14:18:52+14:00") == d::Timestamp{1'748'391'532'000'000'000},
          "venue time: offset +14:00");
    check(ist("2025-05-28T14:18:52-14:00") == d::Timestamp{1'748'492'332'000'000'000},
          "venue time: offset -14:00");
    check(ist("2025-05-28T14:18:52+00:00") == ad::parse_xts_venue_time("2025-05-28T14:18:52", utc),
          "venue time: offset +00:00");
    check(ist("2025-05-28T14:18:52-00:00") == ad::parse_xts_venue_time("2025-05-28T14:18:52", utc),
          "venue time: offset -00:00");
    // Day-first: 05-01 is 5 January, not 1 May.
    check(ist("05-01-2026 12:51:15.736") != ist("2026-05-01T12:51:15"),
          "venue time: new form is day first");
    check(ist("2026-01-05T12:51:15") == d::Timestamp{new_form_whole_ns},
          "venue time: old and new forms agree");

    // Calendar boundaries.
    check(ist("29-02-2024 00:00:00.000") == d::Timestamp{1'709'145'000'000'000'000},
          "venue time: 29 February in a leap year");
    check(ad::parse_xts_venue_time("2000-02-29T00:00:00", utc) ==
              d::Timestamp{951'782'400'000'000'000},
          "venue time: 29 February 2000 (divisible by 400)");
    check(ist("31-12-2261 23:59:59.999") == d::Timestamp{9'214'626'599'999'000'000},
          "venue time: the last accepted instant");
    check(ad::parse_xts_venue_time("1970-01-01T00:00:00", utc) == d::Timestamp{0},
          "venue time: the epoch");
    check(ist("01-01-1970 05:30:00.000") == d::Timestamp{0}, "venue time: the epoch in IST");
    check(ist("31-01-2026 23:59:59.999").has_value() && ist("30-04-2026 00:00:00.000") &&
              ist("31-12-2026 00:00:00.000") && ist("28-02-2026 00:00:00.000"),
          "venue time: last day of each month length");

    // Every other text is refused; nothing is guessed.
    for (const char* bad : {
             "",
             "05-01-2026",
             "05-01-2026 12:51:15",
             "05-01-2026 12:51:15.73",
             "05-01-2026 12:51:15.7360",
             "05-01-2026 12:51:15,736",
             "05-01-2026T12:51:15.736",
             "05/01/2026 12:51:15.736",
             "5-01-2026 12:51:15.7360",
             "05-1-2026 12:51:15.7360",
             "05-01-2026  2:51:15.736",
             "05-01-2026 12:51:15.73a",
             " 5-01-2026 12:51:15.736",
             "05-01-2026 12:51:15.736Z",
             "05-01-2026 12.51:15.736",
             "05-01-2026 12:51.15.736",
             "2025-05-28T14.18:52",
             "2025-05-28T14:18.52",
             "2025/05-28T14:18:52",
             "2025-05/28T14:18:52",
             "05-01/2026 12:51:15.736",
             "05-01-2026 12:51:15.736 ",
             "00-01-2026 12:51:15.736",
             "32-01-2026 12:51:15.736",
             "31-04-2026 12:51:15.736",
             "29-02-2025 12:51:15.736",
             "29-02-2100 12:51:15.736",
             "30-02-2024 12:51:15.736",
             "05-00-2026 12:51:15.736",
             "05-13-2026 12:51:15.736",
             "05-01-2026 24:00:00.000",
             "05-01-2026 12:60:15.736",
             "05-01-2026 12:51:60.000",
             "01-01-1969 23:59:59.999",
             "01-01-2262 00:00:00.000",
             "01-01-1970 05:29:59.999",
             "-5-01-2026 12:51:15.736",
             "+5-01-2026 12:51:15.736",
             "2025-05-28 14:18:52",
             "2025-05-28t14:18:52",
             "2025-05-28T14:18:52Z",
             "2025-05-28T14:18:52.000",
             "2025-05-28T14:18:52+0530",
             "2025-05-28T14:18:52+05:30:00",
             "2025-05-28T14:18:52 05:30",
             "2025-05-28T14:18:52*05:30",
             "2025-05-28T14:18:52+05-30",
             "2025-05-28T14:18:52+05:60",
             "2025-05-28T14:18:52+14:01",
             "2025-05-28T14:18:52-14:01",
             "2025-05-28T14:18:52+15:00",
             "2025-5-28T14:18:52",
             "2025-05-28T14:18:5",
             "2025-02-29T14:18:52",
             "2025-05-28T25:18:52",
             "20250528T141852",
             "1969-12-31T23:59:59",
             "1970-01-01T05:29:59",
             "2262-01-01T00:00:00",
             "28-05-2025 14:18:52",
             "1748422132",
         }) {
        check(!ist(bad).has_value(), std::string{"venue time: refused '"} + bad + "'");
    }
    check(!ad::parse_xts_venue_time(std::string_view{"05-01-2026 12:51:15.736\0", 24}, utc),
          "venue time: refused with a trailing NUL");

    // The injected offset is checked even when the text carries its own.
    for (const std::int64_t offset :
         {ad::max_venue_clock_offset_ns + 1, -ad::max_venue_clock_offset_ns - 1}) {
        check(!ad::parse_xts_venue_time("05-01-2026 12:51:15.736", d::Duration{offset}) &&
                  !ad::parse_xts_venue_time("2025-05-28T14:18:52+05:30", d::Duration{offset}),
              "venue time: injected offset beyond 14 hours refused");
    }
    check(ad::parse_xts_venue_time("05-01-2026 12:51:15.736",
                                   d::Duration{ad::max_venue_clock_offset_ns})
              .has_value(),
          "venue time: injected offset of 14 hours accepted");
}

Members new_build_trade(std::string app_order_id = "\"18001251480000037744\"")
{
    // A synthetic trade frame shaped like the change-log 1.162 sample.
    return {{"AppOrderID", std::move(app_order_id)},
            {"OrderUniqueIdentifier", "\"TP7\""},
            {"ExecutionID", "\"EX-0001\""},
            {"LastTradedQuantity", "10"},
            {"LastTradedPrice", "\"101.25\""},
            {"CumulativeQuantity", "40"},
            {"OrderQuantity", "100"},
            {"OrderStatus", "\"PartiallyFilled\""},
            {"ExchangeTransactTime", "\"05-01-2026 12:51:15.000\""},
            {"LastExecutionTransactTime", "\"05-01-2026 12:51:15.736\""},
            {"OrderGeneratedDateTime", "\"05-01-2026 12:51:14.900\""},
            {"ExchangeTransactTimeAPI", "\"05-01-2026 12:51:15\""}};
}

void test_venue_times_in_events()
{
    // The change-log sample, end to end: string venue order ID, both venue
    // times with milliseconds, carried beside the event.
    {
        Open o;
        o.clock.set_time(t_at(50));
        const auto r = o.t.translate(trade_frame(new_build_trade()));
        check(r.outcome == O::ORDER_EVENT && r.event && r.event->type() == T::PARTIAL_FILL &&
                  r.event->external_order_id() == ext("18001251480000037744") &&
                  r.event->venue_fill_id() && r.event->venue_fill_id()->view() == "EX-0001",
              "venue times: new-build trade translated");
        check(r.exchange_time == d::Timestamp{new_form_whole_ns} &&
                  r.last_execution_time == d::Timestamp{new_form_ns},
              "venue times: new-build trade carries both venue times");
        check(r.event && r.event->event_time() == t_at(50) &&
                  r.event->header().produced_at() == t_at(50),
              "venue times: the event is still timed by the injected clock");
        check(o.t.venue_time_counts() == ad::VenueTimeCounts{2, 0, 0},
              "venue times: two read on a trade");
    }
    // An old-build trade (integer ID, ISO times) carries the same instant.
    {
        Open o;
        auto m =
            with(new_build_trade("555"), "ExchangeTransactTime", "\"2025-05-28T14:18:52+05:30\"");
        m = with(m, "LastExecutionTransactTime", "\"2025-05-28T14:18:52\"");
        const auto r = o.t.translate(trade_frame(m));
        check(r.event && r.event->external_order_id() == ext("555") &&
                  r.exchange_time == d::Timestamp{old_form_ns} &&
                  r.last_execution_time == d::Timestamp{old_form_ns},
              "venue times: old-build trade");
    }
    // Missing or unreadable venue times never change the event.
    {
        Open with_times;
        Open without_times;
        with_times.clock.set_time(t_at(60));
        without_times.clock.set_time(t_at(60));
        const auto a = with_times.t.translate(trade_frame(new_build_trade()));
        const auto b = without_times.t.translate(trade_frame(without(
            without(new_build_trade(), "ExchangeTransactTime"), "LastExecutionTransactTime")));
        check(a.event && b.event && *a.event == *b.event && a.outcome == b.outcome &&
                  a.client_order_id == b.client_order_id && a.observed_at == b.observed_at,
              "venue times: the event is identical with or without venue times");
        check(!b.exchange_time && !b.last_execution_time, "venue times: absent when missing");
        check(without_times.t.venue_time_counts() == ad::VenueTimeCounts{0, 2, 0},
              "venue times: two missing counted");
    }
    for (const char* value :
         {"1767597675736", "null", "true", "[]", "{}", "\"\"", "\"05-01-2026 12:51:15.7\"",
          "\"2025-05-28T14:18:52Z\"", "\"31-02-2026 12:51:15.736\""}) {
        Open o;
        o.clock.set_time(t_at(70));
        const auto r =
            o.t.translate(trade_frame(with(new_build_trade(), "LastExecutionTransactTime", value)));
        check(r.outcome == O::ORDER_EVENT && r.event && r.event->type() == T::PARTIAL_FILL &&
                  r.exchange_time == d::Timestamp{new_form_whole_ns} && !r.last_execution_time,
              std::string{"venue times: unreadable last execution time "} + value +
                  " leaves the fill");
        check(o.t.venue_time_counts() == ad::VenueTimeCounts{1, 0, 1},
              std::string{"venue times: unreadable "} + value + " counted");
        check(o.t.connected() && !o.t.failed(), "venue times: an unreadable time is no gap");
    }
    // Order events carry the exchange time only.
    {
        Open o;
        const auto r = o.t.translate(order_frame(
            with(with(order_members("New"), "ExchangeTransactTime", "\"05-01-2026 12:51:15.000\""),
                 "LastExecutionTransactTime", "\"05-01-2026 12:51:15.736\"")));
        check(r.event && r.event->type() == T::ACK &&
                  r.exchange_time == d::Timestamp{new_form_whole_ns} && !r.last_execution_time,
              "venue times: order event carries the exchange time only");
        check(o.t.venue_time_counts() == ad::VenueTimeCounts{1, 0, 0},
              "venue times: one examined on an order event");
    }
    // Frames without an event carry no venue time and count nothing.
    {
        Open o;
        const auto info = o.t.translate(order_frame(with(
            order_members("PendingNew"), "ExchangeTransactTime", "\"05-01-2026 12:51:15.000\"")));
        expect_no_event(info, "venue times: informational frame");
        const auto bad =
            o.t.translate(trade_frame(with(new_build_trade(), "LastTradedQuantity", "\"10\"")));
        expect_unknown(bad, 7, E::FIELD_TYPE_MISMATCH, "venue times: unreadable trade");
        check(!info.exchange_time && !bad.exchange_time && !bad.last_execution_time &&
                  o.t.venue_time_counts() == ad::VenueTimeCounts{},
              "venue times: none read for frames without an event");
    }
    // The configured offset is used.
    {
        d::ManualClock clock{t_at(0)};
        auto config = make_config();
        config.venue_clock_offset = d::Duration{0};
        auto t = make_translator(clock, std::move(config));
        (void)t.translate(connected());
        const auto r = t.translate(trade_frame(new_build_trade()));
        check(r.last_execution_time == d::Timestamp{new_form_ns + ist_offset_ns},
              "venue times: the configured offset converts wall clock to UTC");
    }
    // String venue order IDs on trades, and the old trade fixture unchanged.
    {
        Open o;
        const auto r = o.t.translate(
            trade_frame(with(trade_members("10", "40", "100"), "AppOrderID", "\"555\"")));
        check(r.event && r.event->external_order_id() == ext("555"),
              "venue times: string venue order ID on a trade");
        expect_unknown(o.t.translate(trade_frame(
                           with(trade_members("10", "40", "100"), "AppOrderID", "\"05\""))),
                       7, E::FIELD_VALUE_INVALID,
                       "venue times: non-canonical string ID on a trade");
    }
}

// ---------------------------------------------------------------------------
// Fill-lag report (TPLAT-087; information only)
// ---------------------------------------------------------------------------

void test_fill_lag()
{
    constexpr std::int64_t ms = 1'000'000;
    const auto th = ad::FillLagThresholds::create(d::Duration{500 * ms}, d::Duration{2'000 * ms},
                                                  d::Duration{1'000 * ms});
    check(th.has_value(), "fill lag: suggested thresholds accepted");
    if (!th) {
        return;
    }
    check(th->warn() == d::Duration{500 * ms} && th->breach() == d::Duration{2'000 * ms} &&
              th->max_negative() == d::Duration{1'000 * ms},
          "fill lag: thresholds kept");

    // Threshold validation.
    check(!ad::FillLagThresholds::create(d::Duration{0}, d::Duration{1}, d::Duration{0}),
          "fill lag: warn 0 refused");
    check(!ad::FillLagThresholds::create(d::Duration{-1}, d::Duration{1}, d::Duration{0}),
          "fill lag: negative warn refused");
    check(!ad::FillLagThresholds::create(d::Duration{2}, d::Duration{1}, d::Duration{0}),
          "fill lag: breach below warn refused");
    check(!ad::FillLagThresholds::create(d::Duration{1}, d::Duration{1}, d::Duration{-1}),
          "fill lag: negative max_negative refused");
    check(ad::FillLagThresholds::create(d::Duration{1}, d::Duration{1}, d::Duration{0}).has_value(),
          "fill lag: smallest thresholds accepted");

    const d::Timestamp venue{old_form_ns};
    struct Case {
        std::int64_t lag_ns;
        ad::FillLagVerdict verdict;
    };
    const Case cases[] = {
        {0, ad::FillLagVerdict::OK},
        {1, ad::FillLagVerdict::OK},
        {500 * ms, ad::FillLagVerdict::OK},
        {500 * ms + 1, ad::FillLagVerdict::WARN},
        {2'000 * ms, ad::FillLagVerdict::WARN},
        {2'000 * ms + 1, ad::FillLagVerdict::BREACH},
        {3'600'000 * ms, ad::FillLagVerdict::BREACH},
        {-1, ad::FillLagVerdict::OK},
        {-1'000 * ms, ad::FillLagVerdict::OK},
        {-1'000 * ms - 1, ad::FillLagVerdict::CLOCK_SKEW},
    };
    for (const Case& c : cases) {
        const auto a = ad::assess_fill_lag(venue, d::Timestamp{old_form_ns + c.lag_ns}, *th);
        check(a.verdict == c.verdict && a.lag == d::Duration{c.lag_ns},
              "fill lag: " + std::to_string(c.lag_ns) + " ns is " +
                  std::string{ad::to_string(c.verdict)});
    }
    check(ad::assess_fill_lag(std::nullopt, venue, *th) ==
              ad::FillLagAssessment{ad::FillLagVerdict::NO_VENUE_TIME, std::nullopt},
          "fill lag: no venue time");
    check(ad::assess_fill_lag(d::Timestamp{std::numeric_limits<std::int64_t>::max()},
                              d::Timestamp{std::numeric_limits<std::int64_t>::min()}, *th) ==
              ad::FillLagAssessment{ad::FillLagVerdict::CLOCK_SKEW, std::nullopt},
          "fill lag: a difference that does not fit is CLOCK_SKEW");

    // The summary counts each verdict and measures OK, WARN, and BREACH only.
    ad::FillLagSummary s;
    check(s.counts == std::array<std::uint64_t, ad::fill_lag_verdict_count>{} && !s.max_lag &&
              s.lag_sum_ns == 0 && s.lag_samples == 0 && !s.lag_sum_saturated,
          "fill lag: empty summary");
    for (const Case& c : cases) {
        s.add(ad::assess_fill_lag(venue, d::Timestamp{old_form_ns + c.lag_ns}, *th));
    }
    s.add(ad::assess_fill_lag(std::nullopt, venue, *th));
    check(s.counts[0] == 5 && s.counts[1] == 2 && s.counts[2] == 2 && s.counts[3] == 1 &&
              s.counts[4] == 1,
          "fill lag: counts per verdict");
    check(s.lag_samples == 9, "fill lag: measured samples exclude skew and no time");
    check(s.max_lag == d::Duration{3'600'000 * ms}, "fill lag: largest lag");
    const std::int64_t want_sum = 0 + 1 + 500 * ms + (500 * ms + 1) + 2'000 * ms +
                                  (2'000 * ms + 1) + 3'600'000 * ms - 1 - 1'000 * ms;
    check(s.lag_sum_ns == want_sum && !s.lag_sum_saturated, "fill lag: sum of measured lags");

    // The sum saturates instead of overflowing; counts keep going.
    ad::FillLagSummary big;
    const auto huge = ad::FillLagAssessment{ad::FillLagVerdict::BREACH,
                                            d::Duration{std::numeric_limits<std::int64_t>::max()}};
    big.add(huge);
    big.add(huge);
    check(big.lag_sum_saturated && big.lag_sum_ns == std::numeric_limits<std::int64_t>::max() &&
              big.counts[2] == 2 && big.lag_samples == 2,
          "fill lag: saturated sum");
    big.add(ad::FillLagAssessment{ad::FillLagVerdict::OK, d::Duration{-1}});
    check(big.lag_sum_saturated && big.lag_sum_ns == std::numeric_limits<std::int64_t>::max() &&
              big.lag_samples == 3 && big.counts[0] == 1,
          "fill lag: a saturated sum stays saturated");
    // An out-of-range verdict is ignored.
    ad::FillLagSummary odd;
    odd.add(ad::FillLagAssessment{static_cast<ad::FillLagVerdict>(ad::fill_lag_verdict_count),
                                  d::Duration{1}});
    check(odd.counts == std::array<std::uint64_t, ad::fill_lag_verdict_count>{} &&
              odd.lag_samples == 0,
          "fill lag: invalid verdict ignored");

    // End to end: a translated new-build fill against its receive time.
    {
        d::ManualClock clock{d::Timestamp{new_form_ns}};
        auto translator = make_translator(clock);
        (void)translator.translate(connected());
        clock.set_time(d::Timestamp{new_form_ns + 600 * ms});
        const auto r = translator.translate(trade_frame(new_build_trade()));
        check(r.observed_at &&
                  ad::assess_fill_lag(r.last_execution_time, *r.observed_at, *th) ==
                      ad::FillLagAssessment{ad::FillLagVerdict::WARN, d::Duration{600 * ms}},
              "fill lag: translated fill 600 ms late is WARN");
    }
}

// ---------------------------------------------------------------------------
// Malformed frames
// ---------------------------------------------------------------------------

void test_malformed()
{
    const std::string good = object(order_members("New"));
    const std::string nested17 = std::string(16, '[') + "1" + std::string(16, ']');
    const std::string nested16 = std::string(15, '[') + "1" + std::string(15, ']');
    const std::string malformed[] = {
        "",
        " ",
        "not json",
        good + "x",
        good + good,
        "[" + good + "]",
        "\"" + good + "\"",
        "null",
        "42",
        R"({"AppOrderID":555,"AppOrderID":556,"OrderUniqueIdentifier":"TP7","OrderStatus":"New"})",
        R"({"AppOrderID":555,"OrderUniqueIdentifier":"TP7","OrderStatus":"New",})",
        R"({"AppOrderID":555 "OrderUniqueIdentifier":"TP7","OrderStatus":"New"})",
        R"({'AppOrderID':555})",
        R"({"AppOrderID":0555,"OrderUniqueIdentifier":"TP7","OrderStatus":"New"})",
        R"({"AppOrderID":555.,"OrderUniqueIdentifier":"TP7","OrderStatus":"New"})",
        R"({"AppOrderID":+555,"OrderUniqueIdentifier":"TP7","OrderStatus":"New"})",
        R"({"AppOrderID":555,"OrderUniqueIdentifier":"TP7","OrderStatus":"New\x"})",
        R"({"AppOrderID":555,"OrderUniqueIdentifier":"TP7","OrderStatus":"\ud800"})",
        R"({"AppOrderID":555,"OrderUniqueIdentifier":"TP7","OrderStatus":"\udc00"})",
        R"({"AppOrderID":555,"OrderUniqueIdentifier":"TP7","OrderStatus":"New)",
        R"({"AppOrderID":555,"OrderUniqueIdentifier":"TP7","OrderStatus":tru})",
        R"({"AppOrderID":555,"OrderUniqueIdentifier":"TP7","x":)" + nested17 + "}",
        std::string{"{\"OrderStatus\":\"N"} + '\n' + "ew\"}",
        std::string{"{\"OrderStatus\":\"N"} + '\xC3' + '\x28' + "\"}",
        std::string{"{\"OrderStatus\":\"N"} + '\xED' + '\xA0' + '\x80' + "\"}",
        std::string{"{\"OrderStatus\":\"N"} + '\xC0' + '\xAF' + "\"}",
        std::string{"{\"OrderStatus\":\"N"} + '\xF4' + '\x90' + '\x80' + '\x80' + "\"}",
        std::string{"{\"OrderStatus\":\"N"} + '\xE2' + '\x82' + "\"}",
    };
    for (const std::string& payload : malformed) {
        Open o;
        expect_gap(o.t.translate(event(order_event_name, payload)), E::PAYLOAD_MALFORMED,
                   "malformed: " + payload);
        check(!o.t.connected(), "malformed: the stream is closed");
    }
    {
        // Valid edge cases still parse: nesting at the limit, escapes, white
        // space, surrogate pairs, valid multi-byte UTF-8, unread members.
        const std::string ok =
            " {\"AppOrderID\" : 555 ,\n\t\"OrderUniqueIdentifier\":\"T\\u0050\\u0037\",\r"
            "\"OrderStatus\":\"New\",\"x\":" +
            nested16 + ",\"y\":\"\\ud83d\\ude00\\/\",\"z\":\"\xE2\x82\xAC\",\"n\":-0.5e-3} ";
        Open o;
        const auto r = o.t.translate(event(order_event_name, ok));
        check(r.outcome == O::ORDER_EVENT && r.client_order_id == d::OrderId{7},
              "malformed: valid edge cases parse");
    }

    // Payload size limit.
    {
        auto c = make_config();
        c.max_payload_bytes = good.size();
        d::ManualClock clock{t_at(0)};
        auto t = make_translator(clock, c);
        (void)t.translate(connected());
        check(t.translate(event(order_event_name, good)).outcome == O::ORDER_EVENT,
              "size: a payload at the limit");
        expect_gap(t.translate(event(order_event_name, good + " ")), E::PAYLOAD_TOO_LARGE,
                   "size: a payload one byte over the limit");
    }

    // Unknown event names are gaps, whatever the payload.
    for (const std::string& name :
         {std::string{"position"}, std::string{"SYNTHETIC-ORDER-EVENT"}, order_event_name + " ",
          std::string{}, std::string{"joined"}, std::string{"logout"}}) {
        Open o;
        expect_gap(o.t.translate(event(name, good)), E::EVENT_UNKNOWN,
                   "event: unknown name '" + name + "'");
    }
    {
        // A malformed payload on an unknown event is still EVENT_UNKNOWN (the
        // name is checked first), and an oversized one too.
        Open o;
        expect_gap(o.t.translate(event("other", "{")), E::EVENT_UNKNOWN,
                   "event: unknown name before payload");
    }
}

// ---------------------------------------------------------------------------
// Clock regression and identity exhaustion (latching)
// ---------------------------------------------------------------------------

void test_latches()
{
    {
        Open o;
        o.clock.set_time(t_at(100));
        (void)o.t.translate(heartbeat());
        o.clock.set_time(t_at(99));
        const auto r = o.t.translate(order_frame(order_members("New")));
        expect_gap(r, E::CLOCK_REGRESSION, "clock: regression");
        check(o.t.failed() && !o.t.connected() && !r.observed_at,
              "clock: regression latches, closes the stream, and has no reading");
        o.clock.set_time(t_at(200));
        expect_gap(o.t.translate(connected()), E::TRANSLATOR_FAILED,
                   "clock: a new connection after the latch");
        expect_gap(o.t.translate(order_frame(order_members("New"))), E::TRANSLATOR_FAILED,
                   "clock: an event after the latch");
        expect_gap(o.t.check_liveness(), E::TRANSLATOR_FAILED, "clock: liveness after the latch");
        check(!o.t.connected(), "clock: never reopened after the latch");
    }
    {
        // Equal readings are not a regression.
        Open o;
        check(o.t.translate(order_frame(order_members("New"))).outcome == O::ORDER_EVENT &&
                  o.t.translate(order_frame(order_members("Cancelled"))).outcome ==
                      O::ORDER_EVENT &&
                  !o.t.failed(),
              "clock: equal readings are fine");
    }
    {
        // A regression seen by a liveness check also latches.
        Open o;
        o.clock.set_time(t_at(-1));
        expect_gap(o.t.check_liveness(), E::CLOCK_REGRESSION, "clock: regression in liveness");
        check(o.t.failed(), "clock: liveness regression latches");
    }
    {
        // Identity exhaustion: the last sequence is used once, then the
        // translator latches.
        auto c = make_config();
        c.first_sequence = d::SequenceNumber{std::numeric_limits<std::uint64_t>::max() - 1};
        d::ManualClock clock{t_at(0)};
        auto t = make_translator(clock, c);
        (void)t.translate(connected());
        const auto a = t.translate(order_frame(order_members("New")));
        const auto b = t.translate(trade_frame(trade_members("10", "40", "100")));
        check(a.event && b.event &&
                  b.event->header().sequence().value() == std::numeric_limits<std::uint64_t>::max(),
              "sequence: the last value is used");
        expect_no_event(t.translate(order_frame(order_members("PendingNew"))),
                        "sequence: informational frames still pass when exhausted");
        expect_gap(t.translate(order_frame(order_members("Cancelled"))), E::SEQUENCE_EXHAUSTED,
                   "sequence: exhaustion");
        check(t.failed() && !t.connected(), "sequence: exhaustion latches");
        expect_gap(t.translate(connected()), E::TRANSLATOR_FAILED, "sequence: after the latch");
    }
}

// ---------------------------------------------------------------------------
// End to end through the mock transport (in-memory; no socket)
// ---------------------------------------------------------------------------

// In-memory transport: records what was opened and replays scripted frames.
// It owns a synthetic endpoint (a reserved RFC 2606 host), as a live transport
// would own its injected endpoint; the translator never sees it.
class MockSocketIoTransport final : public ad::SocketIoTransportPort {
  public:
    std::string endpoint = "wss://stream.xts-synthetic.test";
    bool refuse = false;

    ad::SocketIoOpenStatus open(const ad::SocketIoSubscription& subscription) noexcept override
    {
        opened_.push_back(subscription);
        return refuse ? ad::SocketIoOpenStatus::NOT_STARTED : ad::SocketIoOpenStatus::STARTED;
    }

    std::optional<ad::SocketIoFrame> poll() noexcept override
    {
        if (frames_.empty()) {
            return std::nullopt;
        }
        ad::SocketIoFrame next = std::move(frames_.front());
        frames_.pop_front();
        return next;
    }

    void close() noexcept override { ++closes_; }

    void script(ad::SocketIoFrame frame) { frames_.push_back(std::move(frame)); }
    const std::vector<ad::SocketIoSubscription>& opened() const { return opened_; }
    int closes() const { return closes_; }

  private:
    std::vector<ad::SocketIoSubscription> opened_;
    std::deque<ad::SocketIoFrame> frames_;
    int closes_ = 0;
};

void test_mock_transport_flow()
{
    d::ManualClock clock{t_at(0)};
    auto t = make_translator(clock);
    MockSocketIoTransport transport;
    ad::SocketIoTransportPort& port = transport;

    const auto subscription = t.subscription(session_token());
    check(subscription.has_value() &&
              port.open(subscription.value()) == ad::SocketIoOpenStatus::STARTED,
          "flow: opened through the port");
    check(transport.opened().size() == 1 && transport.opened()[0] == subscription.value(),
          "flow: the transport received the subscription");

    transport.script(connected());
    transport.script(order_frame(order_members("PendingNew")));
    transport.script(order_frame(order_members("New")));
    transport.script(heartbeat());
    transport.script(trade_frame(trade_members("40", "40", "100", "\"EX-A\"")));
    transport.script(order_frame(order_members("PartiallyFilled")));
    transport.script(trade_frame(trade_members("60", "100", "100", "\"EX-B\"")));
    transport.script(order_frame(order_members("Filled")));
    transport.script(disconnected());
    transport.script(order_frame(order_members("Cancelled")));

    std::vector<ad::FrameTranslation> out;
    for (std::int64_t step = 1; auto frame = port.poll(); ++step) {
        clock.set_time(t_at(step));
        out.push_back(t.translate(*frame));
    }
    check(!port.poll().has_value(), "flow: the script is drained");
    const O want[] = {O::NO_EVENT,
                      O::NO_EVENT,
                      O::ORDER_EVENT,
                      O::NO_EVENT,
                      O::ORDER_EVENT,
                      O::NO_EVENT,
                      O::ORDER_EVENT,
                      O::NO_EVENT,
                      O::GAP_RECONCILIATION_REQUIRED,
                      O::GAP_RECONCILIATION_REQUIRED};
    check(out.size() == std::size(want), "flow: one translation per frame");
    for (std::size_t i = 0; i < out.size() && i < std::size(want); ++i) {
        check(out[i].outcome == want[i], "flow: frame " + std::to_string(i) + " is " +
                                             std::string{ad::to_string(want[i])} + ", got " +
                                             describe(out[i]));
    }
    if (out.size() == std::size(want)) {
        check(out[2].event->type() == T::ACK && out[4].event->type() == T::PARTIAL_FILL &&
                  out[4].event->venue_fill_id()->view() == "EX-A" &&
                  out[6].event->type() == T::FULL_FILL &&
                  out[6].event->venue_fill_id()->view() == "EX-B",
              "flow: ACK, then the two fills with their venue IDs");
        check(out[2].event->header().sequence() == d::SequenceNumber{first_sequence} &&
                  out[4].event->header().sequence() == d::SequenceNumber{first_sequence + 1} &&
                  out[6].event->header().sequence() == d::SequenceNumber{first_sequence + 2},
              "flow: consecutive identities for the three events");
        check(out[8].signal->reason == E::DISCONNECTED && out[9].signal->reason == E::NOT_CONNECTED,
              "flow: the disconnect is a gap and the late event is not translated");
    }

    // The caller closes and reopens after a gap; a refused open leaves the
    // stream closed (the translator never assumes a connection).
    port.close();
    transport.refuse = true;
    check(port.open(t.subscription(session_token()).value()) == ad::SocketIoOpenStatus::NOT_STARTED,
          "flow: a refused open");
    expect_gap(t.check_liveness(), E::NOT_CONNECTED, "flow: still closed after a refused open");
    check(transport.closes() == 1 && transport.opened().size() == 2,
          "flow: one close and two opens, all to the mock");
}

// ---------------------------------------------------------------------------
// Citations (ADR-0004 E1)
// ---------------------------------------------------------------------------

// TPLAT-085 (ADR-0004 E2-A2): a frame may carry binary attachments. The
// translator reads text payloads only, so a frame with attachments translates
// exactly as the same frame without them.
void test_binary_attachments()
{
    for (const char* status : {"New", "PendingNew", "Replaced"}) {
        Open plain;
        Open with;
        plain.clock.set_time(t_at(42));
        with.clock.set_time(t_at(42));
        const ad::SocketIoFrame text = order_frame(order_members(status));
        ad::SocketIoFrame binary = text;
        binary.attachments = {{0x01, 0x02, 0x03}, {}};
        check(text.attachments.empty() && plain.t.translate(text) == with.t.translate(binary),
              std::string{"attachments: an order event ("} + status +
                  ") translates as without attachments");
    }
    Open o;
    ad::SocketIoFrame keepalive = heartbeat();
    keepalive.attachments = {{0xFF}};
    check(o.t.translate(keepalive).outcome == O::NO_EVENT && o.t.connected(),
          "attachments: a keep-alive with attachments is still a keep-alive");
}

void test_citations()
{
    std::set<std::string_view> names;
    for (const ad::SocketIoWireCitation& c : ad::socketio_wire_citations) {
        check(!c.name.empty() && names.insert(c.name).second,
              "citation: distinct name " + std::string{c.name});
        check(c.label == "UNCONFIRMED", "citation: " + std::string{c.name} + " is UNCONFIRMED");
        check(!c.open_questions[0].empty() && !c.questionnaire_items[0].empty(),
              "citation: " + std::string{c.name} + " cites a question and an item");
    }
    check(names.size() == ad::socketio_wire_citation_count, "citation: count");
    for (const ad::XtsStreamStatusMapping& m : ad::xts_stream_statuses) {
        check(names.contains(m.wire), "citation: status " + std::string{m.wire} + " is cited");
    }
    // The fill identifier cites the fill-identity questions (ADR-0004 E6).
    for (const ad::SocketIoWireCitation& c : ad::socketio_wire_citations) {
        if (c.name == ad::xts_stream_wire::execution_id) {
            check(c.questionnaire_items[0] == "XTS-01", "citation: fill ID cites XTS-01");
        }
    }
}

// ---------------------------------------------------------------------------
// Source scans (ADR-0004 E1, E3, E4): no network, host names, endpoint
// paths, ambient time, I/O, threads, randomness, or assert; only the allowed
// includes; no string literal in the translator source
// ---------------------------------------------------------------------------

constexpr std::string_view banned_tokens[] = {
    // Ambient time.
    "system_clock", "steady_clock", "high_resolution_clock", "utc_clock", "file_clock", "<chrono>",
    "<ctime>", "<time.h>", "std::time(", "timespec_get", "gettimeofday", "clock_gettime",
    "GetSystemTime", "GetTickCount", "QueryPerformanceCounter", "SystemClock",
    // File I/O and environment.
    "<windows.h>", "<fstream>", "<iostream>", "<cstdio>", "<stdio.h>", "<filesystem>", "<io.h>",
    "<unistd.h>", "fopen", "CreateFile", "getenv", "printf", "std::cout",
    // Network (ADR-0004 E4).
    "<winsock", "<ws2", "<sys/socket.h>", "<netinet", "<netdb.h>", "WSAStartup", "socket(",
    "getaddrinfo", "gethostbyname", "WinHttp", "InternetOpen", "curl_", "<curl", "localhost",
    "127.0.0.1", "websocketpp", "boost/asio", "<asio", "sio_client", "socket.io-client",
    // Threads and randomness.
    "<thread>", "std::thread", "std::jthread", "<mutex>", "<atomic>", "<future>", "std::async",
    "CreateThread", "_beginthread", "<condition_variable>", "<random>", "rand(", "random_device",
    "mt19937",
    // Debug-only checks.
    "<cassert>", "assert(",
    // No other component, no request creation, no send path, no REST layer.
    "ExecutionRequestIssuer", "ExecutionIssuanceKey", "::issue(", "trading_platform::rms",
    "trading_platform/rms/", "trading_platform/audit/", "trading_platform/execution/",
    "trading_platform/orchestration/", "trading_platform/kill_switch/",
    "trading_platform/reconciliation/", "trading_platform/replay/",
    "trading_platform/observability/", "trading_platform/shadow/", "trading_platform/sandbox/",
    "xts_rest_translator", "http_transport_port", "XtsRestTranslator", "XtsSessionToken",
    "OperatorConsole", "submit"};

std::string lower(std::string_view text)
{
    std::string out{text};
    for (char& c : out) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

// The string literals of a source text (escape sequences kept as written).
std::vector<std::string> string_literals(const std::string& text)
{
    std::vector<std::string> out;
    bool in_line_comment = false;
    bool in_block_comment = false;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        const char next = i + 1 < text.size() ? text[i + 1] : '\0';
        if (in_line_comment) {
            in_line_comment = c != '\n';
            continue;
        }
        if (in_block_comment) {
            if (c == '*' && next == '/') {
                in_block_comment = false;
                ++i;
            }
            continue;
        }
        if (c == '/' && next == '/') {
            in_line_comment = true;
            continue;
        }
        if (c == '/' && next == '*') {
            in_block_comment = true;
            continue;
        }
        if (c == '\'') {
            i += (next == '\\') ? 3 : 2;  // A character literal.
            continue;
        }
        if (c != '"') {
            continue;
        }
        std::string literal;
        for (++i; i < text.size() && text[i] != '"'; ++i) {
            if (text[i] == '\\' && i + 1 < text.size()) {
                literal.push_back(text[i++]);
            }
            literal.push_back(text[i]);
        }
        out.push_back(literal);
    }
    return out;
}

bool upper_name(std::string_view s)
{
    if (s.empty()) {
        return false;
    }
    for (const char c : s) {
        if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_')) {
            return false;
        }
    }
    return true;
}

bool citation_id(std::string_view s)
{
    const auto digits2 = [](std::string_view t) {
        return t.size() == 2 && std::isdigit(static_cast<unsigned char>(t[0])) != 0 &&
               std::isdigit(static_cast<unsigned char>(t[1])) != 0;
    };
    return s.empty() || (s.size() == 3 && s[0] == 'Q' && digits2(s.substr(1))) ||
           (s.size() == 6 && s.starts_with("XTS-") && digits2(s.substr(4)));
}

// A literal that could be a URL, host name, or endpoint path.
bool location_like(std::string_view literal)
{
    if (literal.find("://") != std::string_view::npos || literal.starts_with("/") ||
        literal.starts_with("\\")) {
        return true;
    }
    for (std::size_t i = 1; i + 1 < literal.size(); ++i) {
        if (literal[i] == '.' && std::isalnum(static_cast<unsigned char>(literal[i - 1])) != 0 &&
            std::isalpha(static_cast<unsigned char>(literal[i + 1])) != 0) {
            return true;  // host.name
        }
    }
    return false;
}

std::vector<std::string> findings_in(const std::string& text)
{
    std::vector<std::string> found;
    for (const std::string_view token : banned_tokens) {
        if (text.find(token) != std::string::npos) {
            found.emplace_back(token);
        }
    }
    const std::string folded = lower(text);
    for (const std::string_view word :
         {"http://", "https://", "wss://", "ws://", ".com", ".net", ".in/", ".io/", "/socket.io"}) {
        if (folded.find(word) != std::string::npos) {
            found.emplace_back(word);
        }
    }
    for (const std::string& literal : string_literals(text)) {
        if (location_like(literal)) {
            found.push_back("literal \"" + literal + "\"");
        }
    }
    return found;
}

void check_includes(const std::filesystem::path& file, const std::string& text)
{
    std::istringstream lines{text};
    std::string line;
    while (std::getline(lines, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.rfind("#include <trading_platform/", 0) == 0) {
            const bool allowed =
                line.rfind("#include <trading_platform/domain/", 0) == 0 ||
                line == "#include <trading_platform/adapters/socketio_transport_port.hpp>" ||
                line == "#include <trading_platform/adapters/xts_socketio_translator.hpp>";
            check(allowed, "scan: allowed include in " + file.string() + ": " + line);
        } else if (line.rfind("#include \"", 0) == 0) {
            check(false, "scan: no quoted include in " + file.string() + ": " + line);
        }
    }
}

void test_source_scan(const std::filesystem::path& root)
{
    const auto inc = root / "include" / "trading_platform" / "adapters";
    const auto port_header = inc / "socketio_transport_port.hpp";
    const auto translator_header = inc / "xts_socketio_translator.hpp";
    const auto source = root / "src" / "adapter_xts_socketio" / "xts_socketio_translator.cpp";
    const auto cmake = root / "src" / "adapter_xts_socketio" / "CMakeLists.txt";

    for (const auto& file : {port_header, translator_header, source, cmake}) {
        const std::string text = read_text(file);
        for (const std::string& finding : findings_in(text)) {
            check(false, "scan: '" + finding + "' in " + file.string());
        }
        check_includes(file, text);
    }

    // The translator source has no string literal: every wire name and value
    // comes from a cited constant in the header.
    check(string_literals(read_text(source)).empty(), "scan: no string literal in the source");

    // Header literals: cited wire names, citation identifiers, the label, and
    // enum names only (no channel or namespace name: those are injected).
    std::set<std::string_view> cited;
    for (const ad::SocketIoWireCitation& c : ad::socketio_wire_citations) {
        cited.insert(c.name);
    }
    for (const std::string& literal : string_literals(read_text(translator_header))) {
        const bool allowed = cited.contains(literal) || citation_id(literal) || upper_name(literal);
        check(allowed, "scan: header literal is cited or a name: \"" + literal + "\"");
    }
    for (const std::string& literal : string_literals(read_text(port_header))) {
        check(upper_name(literal), "scan: port header literal is an enum name: " + literal);
    }

    // The target links domain_contracts only: no network library, no other
    // component, and not the REST layer (TPLAT-062 Gate 0 B3).
    const std::string cm = lower(read_text(cmake));
    for (const std::string_view lib :
         {"ws2_32", "wsock32", "winhttp", "wininet", "curl", "httpapi", "websocket", "ssl",
          "audit_api", "execution_api", "orchestration", "kill_switch", "rms", "xts_sandbox",
          "adapter_xts_rest", "adapter_sim_matcher"}) {
        check(cm.find(std::string{"        "} + std::string{lib} + "\n") == std::string::npos,
              "scan: adapter_xts_socketio does not link " + std::string{lib});
    }
    check(cm.find("        domain_contracts\n") != std::string::npos,
          "scan: adapter_xts_socketio links domain_contracts");

    // Nothing in production includes the translator or the transport port
    // (only tests use them until a composition root exists, ADR-0004 E2),
    // except the TPLAT-064 composition root (include/.../runner and
    // src/platform_runner; Gate 0 ruling C3), which its own test scans, and
    // the TPLAT-085 market-data adapter, which reads the port's frames (not
    // the translator) and which xts_market_data_test scans.
    const auto md_header = inc / "xts_market_data_adapter.hpp";
    const auto md_dir = root / "src" / "adapter_xts_market_data";
    std::size_t market_data_files = 0;
    std::size_t scanned = 0;
    for (const auto& dir : {root / "include", root / "src"}) {
        std::error_code ec;
        for (std::filesystem::recursive_directory_iterator it(dir, ec), end; !ec && it != end;
             it.increment(ec)) {
            const auto ext = it->path().extension();
            if (!it->is_regular_file() || (ext != ".hpp" && ext != ".cpp")) {
                continue;
            }
            const auto parent = it->path().parent_path().filename();
            if (parent == "runner" || parent == "platform_runner") {
                continue;
            }
            std::error_code eq;
            if (std::filesystem::equivalent(it->path(), port_header, eq) ||
                std::filesystem::equivalent(it->path(), translator_header, eq) ||
                std::filesystem::equivalent(it->path(), source, eq)) {
                continue;
            }
            ++scanned;
            const std::string text = read_text(it->path());
            if (std::filesystem::equivalent(it->path(), md_header, eq) ||
                std::filesystem::equivalent(it->path().parent_path(), md_dir, eq)) {
                ++market_data_files;
                check(text.find("adapters/xts_socketio_translator.hpp") == std::string::npos,
                      "scan: the market-data adapter does not include the translator: " +
                          it->path().string());
                continue;
            }
            check(text.find("adapters/xts_socketio_translator.hpp") == std::string::npos &&
                      text.find("adapters/socketio_transport_port.hpp") == std::string::npos,
                  "scan: no translator or transport include in " + it->path().string());
        }
        check(!ec, "scan: production tree scanned: " + dir.string());
    }
    check(scanned > 30u, "scan: production sources scanned (" + std::to_string(scanned) + ")");
    check(market_data_files == 3u, "scan: the exemption covers exactly the market-data adapter "
                                   "header and its two sources (" +
                                       std::to_string(market_data_files) + ")");

    // This test uses reserved hosts only (ADR-0004 E3; RFC 2606).
    const std::string self = read_text(root / "tests" / "test_xts_socketio_translator.cpp");
    std::size_t urls = 0;
    for (std::size_t pos = self.find("://"); pos != std::string::npos;
         pos = self.find("://", pos + 3)) {
        std::size_t end = pos + 3;
        while (end < self.size() && self[end] != '"' && self[end] != '/' && self[end] != ' ') {
            ++end;
        }
        const std::string host = self.substr(pos + 3, end - pos - 3);
        if (host.empty() || host == "\")" || host.front() == '"' || host == "\"," ||
            host.front() == ',') {
            continue;  // The scan tokens themselves.
        }
        ++urls;
        check(host.ends_with(".test") || host.ends_with(".invalid") || host.ends_with(".example"),
              "scan: test host is reserved: " + host);
    }
    check(urls >= 1, "scan: the mock transport's endpoint was checked");

    // Positive and negative controls.
    check(!findings_in("auto u = \"wss" + std::string{"://"} + "feed.example.com/stream\";\n")
               .empty(),
          "scan: detects a URL (positive control)");
    check(!findings_in("const char* h = \"orders.venue-synthetic.test\";\n").empty(),
          "scan: detects a host name literal (positive control)");
    check(!findings_in("const char* p = \"/interactive\";\n").empty(),
          "scan: detects a namespace or path literal (positive control)");
    check(!findings_in("#include <winsock2.h>\n").empty(),
          "scan: detects a network header (positive control)");
    check(!findings_in("#include <chrono>\n").empty(),
          "scan: detects ambient time (positive control)");
    check(!findings_in("#include <trading_platform/adapters/xts_rest_translator.hpp>\n").empty(),
          "scan: detects the REST layer (positive control)");
    check(
        !findings_in(read_text(root / "src" / "adapter_file_journal" / "file_journal.cpp")).empty(),
        "scan: detects file I/O (positive control)");
    check(findings_in("// see \"a/b.c\"\nconst char* x = \"application/json\";\n").empty(),
          "scan: ignores comments and media types (negative control)");
    check(string_literals("a(\"x\\\"y\", 'q', \"z\");") == std::vector<std::string>{"x\\\"y", "z"},
          "scan: string literal extraction (control)");
}

}  // namespace

int main(int argc, char** argv)
{
    if (argc != 2) {
        std::fprintf(stderr, "usage: xts_socketio_translator_test <repository root>\n");
        return 2;
    }
    const std::filesystem::path root{argv[1]};

    test_config();
    test_subscription_and_token();
    test_connection_signals();
    test_order_events();
    test_trade_events();
    test_venue_time_parser();
    test_venue_times_in_events();
    test_fill_lag();
    test_malformed();
    test_latches();
    test_mock_transport_flow();
    test_binary_attachments();
    test_citations();
    test_source_scan(root);

#ifdef NDEBUG
    const bool ndebug_defined = true;
#else
    const bool ndebug_defined = false;
#endif
    std::printf("xts_socketio_translator_test: %d checks, %d failures (NDEBUG %s)\n", g_checks,
                g_failures, ndebug_defined ? "defined" : "not defined");
    return g_failures == 0 ? 0 : 1;
}
