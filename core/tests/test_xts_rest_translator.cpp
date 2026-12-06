// Tests for the offline Symphony XTS v2 REST translation layer (TPLAT-061;
// ADR-0004 E1-E3, E5): configuration checks; session, placement, cancel, and
// order book requests and responses, carried by an in-memory mock transport;
// fail-closed parsing (malformed or non-strict JSON, missing fields, wrong
// types, unknown statuses, inconsistent records, inexact or out-of-range
// numbers); outcome classification (only a transport NOT_SENT is "not sent";
// every other non-success placement or cancel is OUTCOME_UNKNOWN; an
// unreadable order book is an error, never "not found"); credential and
// session token opacity; clock regression; the UNCONFIRMED wire citations
// (well-formed and covering every mapped status); and source scans (no
// network, host names, endpoint paths, ambient time, I/O, threads, randomness,
// or assert; no string literal in the translator source).
// Self-contained and offline; no external test framework.
//
// Usage: xts_rest_translator_test <repository root>
// The repository root is used only to read the translator sources. Time comes
// only from a ManualClock; no test opens a socket or resolves a name; every
// host is an RFC 2606 reserved name and every path, key, and token is
// synthetic. No value is a confirmed venue behaviour. The test writes no
// files. Checks are runtime code and are unaffected by
// NDEBUG (ADR-0002 decision 7).

#include <trading_platform/adapters/http_transport_port.hpp>
#include <trading_platform/adapters/xts_rest_translator.hpp>
#include <trading_platform/domain/clock.hpp>
#include <trading_platform/domain/contracts.hpp>
#include <trading_platform/domain/primitives.hpp>

#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <fstream>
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

// Test stand-in for the RMS issuer, the only class allowed to create an
// ExecutionIssuanceKey (same pattern as sim_matcher_test). This test does not
// link rms, so the real definition is not part of the program.
namespace trading_platform::rms {

class ExecutionRequestIssuer {
  public:
    static d::Result<d::ExecutionRequest> issue(d::ContractHeader header,
                                                d::OrderId client_order_id,
                                                const d::RiskDecision& decision, d::Timestamp now)
    {
        return d::ExecutionRequest::issue(d::ExecutionIssuanceKey{}, std::move(header),
                                          client_order_id, decision, d::KillSwitchEpoch{1}, now);
    }
};

}  // namespace trading_platform::rms

namespace {

using trading_platform::rms::ExecutionRequestIssuer;
using E = ad::XtsRestError;
using O = ad::SendOutcome;
using S = d::OrderState;

// ---------------------------------------------------------------------------
// Compile-time properties
// ---------------------------------------------------------------------------

// Reported numeric values never move.
static_assert(static_cast<int>(E::CONFIG_BASE_URI_INVALID) == 0);
static_assert(static_cast<int>(E::TRANSPORT_NOT_SENT) == 9);
static_assert(static_cast<int>(E::STATUS_UNKNOWN) == 18);
static_assert(static_cast<int>(E::RESOURCE_EXHAUSTED) == 24);
static_assert(ad::xts_rest_error_count == 25);
static_assert(static_cast<int>(ad::TransportFailure::NOT_SENT) == 0);
static_assert(static_cast<int>(ad::TransportFailure::OUTCOME_UNKNOWN) == 1);
static_assert(static_cast<int>(O::ACCEPTED) == 0 && static_cast<int>(O::NOT_SENT) == 1 &&
              static_cast<int>(O::OUTCOME_UNKNOWN) == 2);

template <typename Enum, typename Count> constexpr bool all_named(Count count)
{
    for (Count v = 0; v < count; ++v) {
        if (ad::to_string(static_cast<Enum>(v)) == "INVALID") {
            return false;
        }
    }
    return ad::to_string(static_cast<Enum>(count)) == "INVALID";
}
static_assert(all_named<E>(ad::xts_rest_error_count));
static_assert(all_named<ad::TransportFailure>(ad::transport_failure_count));
static_assert(all_named<ad::SendOutcome>(ad::send_outcome_count));
static_assert(all_named<ad::HttpMethod>(ad::http_method_count));

// The transport is an abstract port whose send() cannot throw.
static_assert(std::is_abstract_v<ad::HttpTransportPort>);
static_assert(
    noexcept(std::declval<ad::HttpTransportPort&>().send(std::declval<const ad::HttpRequest&>())));

// Every translator entry point is noexcept (failures are values).
static_assert(noexcept(ad::XtsRestTranslator::create(std::declval<ad::XtsRestConfig>(),
                                                     std::declval<const d::Clock&>())));
static_assert(noexcept(std::declval<ad::XtsRestTranslator&>().session_request(
    std::declval<const ad::XtsAppKey&>(), std::declval<const ad::XtsSecretKey&>())));
static_assert(noexcept(std::declval<ad::XtsRestTranslator&>().parse_session_response(
    std::declval<const ad::HttpResult&>())));
static_assert(noexcept(std::declval<ad::XtsRestTranslator&>().place_order_request(
    std::declval<const d::ExecutionRequest&>(), std::declval<const ad::XtsSessionToken&>())));
static_assert(noexcept(std::declval<ad::XtsRestTranslator&>().parse_place_order_response(
    d::OrderId{1}, std::declval<const ad::HttpResult&>())));
static_assert(noexcept(std::declval<ad::XtsRestTranslator&>().cancel_order_request(
    d::OrderId{1}, std::declval<const d::ExternalOrderId&>(),
    std::declval<const ad::XtsSessionToken&>())));
static_assert(noexcept(std::declval<ad::XtsRestTranslator&>().parse_cancel_order_response(
    std::declval<const d::ExternalOrderId&>(), std::declval<const ad::HttpResult&>())));
static_assert(noexcept(std::declval<ad::XtsRestTranslator&>().order_book_request(
    std::declval<const ad::XtsSessionToken&>())));
static_assert(noexcept(std::declval<ad::XtsRestTranslator&>().parse_order_book_response(
    std::declval<const ad::HttpResult&>())));
static_assert(noexcept(ad::find_order(std::declval<const ad::XtsOrderBook&>(), d::OrderId{1})));

// Credentials and tokens are opaque: no default construction, no accessor,
// no comparison, no conversion to text, and no stream output (ADR-0004 E5).
template <typename T>
concept readable = requires(const T& t) { t.value_; };
template <typename T>
concept comparable = requires(const T& a, const T& b) { a == b; };
template <typename T>
concept streamable = requires(std::ostream& os, const T& t) { os << t; };
template <typename T>
concept stringable = requires(const T& t) { std::string{t}; };
template <typename T>
concept viewable = requires(const T& t) { t.view(); };

template <typename T> constexpr bool opaque()
{
    return !std::is_default_constructible_v<T> && !readable<T> && !comparable<T> &&
           !streamable<T> && !stringable<T> && !viewable<T> &&
           !std::is_convertible_v<T, std::string> && !std::is_convertible_v<T, std::string_view>;
}
static_assert(opaque<ad::XtsAppKey>());
static_assert(opaque<ad::XtsSecretKey>());
static_assert(opaque<ad::XtsSessionToken>());
// The three kinds never convert into one another.
static_assert(!std::is_convertible_v<ad::XtsAppKey, ad::XtsSecretKey>);
static_assert(!std::is_convertible_v<ad::XtsSecretKey, ad::XtsSessionToken>);
static_assert(!std::is_convertible_v<ad::XtsSessionToken, ad::XtsAppKey>);

// No construction of a translator without the factory.
static_assert(!std::is_default_constructible_v<ad::XtsRestTranslator>);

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

template <typename T> void expect_error(const ad::XtsResult<T>& got, E want, std::string_view what)
{
    const bool ok = !got.has_value() && got.error() == want;
    check(ok,
          std::string{what} + ": expected " + std::string{ad::to_string(want)} + ", got " +
              (got.has_value() ? std::string{"a value"} : std::string{ad::to_string(got.error())}));
}

std::string describe(const std::optional<E>& fault)
{
    return fault ? std::string{ad::to_string(*fault)} : std::string{"none"};
}

std::string read_text(const std::filesystem::path& file)
{
    std::ifstream in(file, std::ios::binary);
    check(static_cast<bool>(in), "open " + file.string());
    std::ostringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
}

// ---------------------------------------------------------------------------
// Fixtures (synthetic data only; RFC 2606 reserved host)
// ---------------------------------------------------------------------------

constexpr std::int64_t base_ns = 1'700'000'000'000'000'000;
constexpr std::int64_t expiry_offset = 1'000'000;
constexpr std::uint64_t venue_instrument = 424242;
constexpr std::uint64_t other_venue_instrument = 515151;

const std::string base_uri = "https://venue.xts-synthetic.test";

d::Timestamp t_at(std::int64_t offset) { return d::Timestamp{base_ns + offset}; }

ad::XtsRestConfig make_config()
{
    ad::XtsRestConfig c;
    c.base_uri = base_uri;
    c.session_path = "/synthetic-session";
    c.place_order_path = "/synthetic-place";
    c.cancel_order_path = "/synthetic-cancel";
    c.order_book_path = "/synthetic-book";
    c.session_source = "SRC_SYNTH";
    c.exchange_segment = "SEG_SYNTH";
    c.product_type = "PROD_SYNTH";
    c.order_identifier_prefix = "TP";
    c.order_identifier_max_length = 30;
    c.instruments = {ad::XtsInstrumentMapping{d::InstrumentId{101}, venue_instrument},
                     ad::XtsInstrumentMapping{d::InstrumentId{102}, other_venue_instrument}};
    c.max_body_bytes = 64 * 1024;
    return c;
}

ad::XtsRestTranslator make_translator(const d::Clock& clock,
                                      ad::XtsRestConfig config = make_config())
{
    auto t = ad::XtsRestTranslator::create(std::move(config), clock);
    if (!t.has_value()) {
        check(false, "fixture translator created");
        std::abort();
    }
    return t.value();
}

ad::XtsAppKey app_key() { return *ad::XtsAppKey::create("<synthetic-app-key>"); }
ad::XtsSecretKey secret_key() { return *ad::XtsSecretKey::create("<synthetic-secret-key>"); }
ad::XtsSessionToken session_token()
{
    return *ad::XtsSessionToken::create("<synthetic-session-token>");
}

d::ContractHeader contract_header(std::uint64_t n, d::Timestamp when)
{
    return d::ContractHeader::create(d::ContractId{n}, d::ProducerId{7}, d::SequenceNumber{n}, when)
        .value();
}

d::ConfigRecord config_record()
{
    d::Sha256Digest::Bytes bytes{};
    bytes[0] = 0x5a;
    return d::ConfigRecord{d::ConfigVersion::create("xts-rest-test-v1").value(),
                           d::Sha256Digest{bytes}};
}

d::OrderTerms terms(std::uint64_t instrument, d::Side side, std::int64_t quantity,
                    d::OrderType type, std::optional<d::Price> limit, d::TimeInForce tif)
{
    return d::OrderTerms::create(d::InstrumentId{instrument}, d::StrategyId{5}, side,
                                 d::Quantity{quantity}, type, limit, tif)
        .value();
}

d::ExecutionRequest make_request(std::uint64_t order_id, const d::OrderTerms& t)
{
    const d::Timestamp decided = t_at(0);
    const auto intent = d::OrderIntent::create(contract_header(order_id * 10 + 1, decided),
                                               d::IntentId{order_id}, t)
                            .value();
    const auto decision = d::RiskDecision::approve(contract_header(order_id * 10 + 2, decided),
                                                   d::RiskDecisionId{order_id}, intent,
                                                   config_record(), decided, t_at(expiry_offset))
                              .value();
    return ExecutionRequestIssuer::issue(contract_header(order_id * 10 + 3, decided),
                                         d::OrderId{order_id}, decision, decided)
        .value();
}

d::ExecutionRequest buy_limit(std::uint64_t order_id = 7)
{
    return make_request(order_id, terms(101, d::Side::BUY, 100, d::OrderType::LIMIT,
                                        d::Price::from_units(1'000'000), d::TimeInForce::DAY));
}

d::ExternalOrderId ext(std::string_view text) { return *d::ExternalOrderId::create(text); }

ad::HttpResult ok_response(std::string body) { return ad::HttpResponse{200, {}, std::move(body)}; }

ad::HttpResult status_response(std::uint16_t status, std::string body)
{
    return ad::HttpResponse{status, {}, std::move(body)};
}

std::string success_object(const std::string& result)
{
    return R"({"type":"success","result":)" + result + "}";
}

// In-memory mock transport: answers with scripted results, in order, and
// records every request it is given. It opens no connection.
class MockHttpTransport final : public ad::HttpTransportPort {
  public:
    void script(ad::HttpResult result) { scripted_.push_back(std::move(result)); }

    [[nodiscard]] ad::HttpResult send(const ad::HttpRequest& request) noexcept override
    {
        sent_.push_back(request);
        if (scripted_.empty()) {
            return ad::TransportFailure::OUTCOME_UNKNOWN;
        }
        ad::HttpResult next = std::move(scripted_.front());
        scripted_.pop_front();
        return next;
    }

    const std::vector<ad::HttpRequest>& sent() const noexcept { return sent_; }

  private:
    std::deque<ad::HttpResult> scripted_;
    std::vector<ad::HttpRequest> sent_;
};

const ad::HttpHeader* header_named(const ad::HttpRequest& r, std::string_view name)
{
    for (const ad::HttpHeader& h : r.headers) {
        if (h.name == name) {
            return &h;
        }
    }
    return nullptr;
}

// ---------------------------------------------------------------------------
// Configuration
// ---------------------------------------------------------------------------

void expect_config_error(void (*mutate)(ad::XtsRestConfig&), E want, std::string_view what)
{
    const d::ManualClock clock{t_at(0)};
    ad::XtsRestConfig c = make_config();
    mutate(c);
    expect_error(ad::XtsRestTranslator::create(std::move(c), clock), want, what);
}

void test_config()
{
    const d::ManualClock clock{t_at(0)};
    check(ad::XtsRestTranslator::create(make_config(), clock).has_value(),
          "config: the fixture configuration is accepted");

    expect_config_error([](ad::XtsRestConfig& c) { c.base_uri.clear(); },
                        E::CONFIG_BASE_URI_INVALID, "config: empty base URI");
    expect_config_error([](ad::XtsRestConfig& c) { c.base_uri += " x"; },
                        E::CONFIG_BASE_URI_INVALID, "config: base URI with a space");
    expect_config_error([](ad::XtsRestConfig& c) { c.base_uri.push_back('\n'); },
                        E::CONFIG_BASE_URI_INVALID, "config: base URI with a control character");
    expect_config_error(
        [](ad::XtsRestConfig& c) { c.base_uri.assign(ad::max_base_uri_size + 1, 'a'); },
        E::CONFIG_BASE_URI_INVALID, "config: base URI too long");
    expect_config_error([](ad::XtsRestConfig& c) { c.session_path.clear(); },
                        E::CONFIG_PATH_INVALID, "config: empty session path");
    expect_config_error([](ad::XtsRestConfig& c) { c.place_order_path = "/p?x=1"; },
                        E::CONFIG_PATH_INVALID, "config: placement path with a query");
    expect_config_error([](ad::XtsRestConfig& c) { c.cancel_order_path = "/c#f"; },
                        E::CONFIG_PATH_INVALID, "config: cancel path with a fragment");
    expect_config_error([](ad::XtsRestConfig& c) { c.order_book_path = "/b k"; },
                        E::CONFIG_PATH_INVALID, "config: order book path with a space");
    expect_config_error([](ad::XtsRestConfig& c) { c.session_source.clear(); },
                        E::CONFIG_VALUE_INVALID, "config: empty session source");
    expect_config_error([](ad::XtsRestConfig& c) { c.exchange_segment = "SEG\"X"; },
                        E::CONFIG_VALUE_INVALID, "config: segment with a quote");
    expect_config_error([](ad::XtsRestConfig& c) { c.product_type.assign(33, 'P'); },
                        E::CONFIG_VALUE_INVALID, "config: product type too long");
    expect_config_error([](ad::XtsRestConfig& c) { c.order_identifier_prefix.clear(); },
                        E::CONFIG_VALUE_INVALID, "config: empty identifier prefix");
    expect_config_error([](ad::XtsRestConfig& c) { c.order_identifier_prefix = "T-P"; },
                        E::CONFIG_VALUE_INVALID, "config: prefix not letters and digits");
    expect_config_error([](ad::XtsRestConfig& c) { c.order_identifier_max_length = 21; },
                        E::CONFIG_IDENTIFIER_LENGTH_INVALID,
                        "config: limit cannot hold prefix plus 20 digits (never truncate)");
    expect_config_error([](ad::XtsRestConfig& c) { c.order_identifier_max_length = 65; },
                        E::CONFIG_IDENTIFIER_LENGTH_INVALID, "config: limit above 64");
    expect_config_error([](ad::XtsRestConfig& c) { c.instruments.clear(); },
                        E::CONFIG_INSTRUMENTS_INVALID, "config: no instruments");
    expect_config_error(
        [](ad::XtsRestConfig& c) { c.instruments[1].instrument = c.instruments[0].instrument; },
        E::CONFIG_INSTRUMENTS_INVALID, "config: instrument mapped twice");
    expect_config_error(
        [](ad::XtsRestConfig& c) {
            c.instruments[1].exchange_instrument_id = c.instruments[0].exchange_instrument_id;
        },
        E::CONFIG_INSTRUMENTS_INVALID, "config: venue instrument shared (not one-to-one)");
    expect_config_error([](ad::XtsRestConfig& c) { c.instruments[0].exchange_instrument_id = 0; },
                        E::CONFIG_INSTRUMENTS_INVALID, "config: zero venue instrument");
    expect_config_error(
        [](ad::XtsRestConfig& c) { c.instruments[0].instrument = d::InstrumentId{0}; },
        E::CONFIG_INSTRUMENTS_INVALID, "config: invalid platform instrument");
    expect_config_error([](ad::XtsRestConfig& c) { c.max_body_bytes = 0; },
                        E::CONFIG_BODY_LIMIT_INVALID, "config: zero body limit");
    expect_config_error([](ad::XtsRestConfig& c) { c.max_body_bytes = ad::max_body_limit + 1; },
                        E::CONFIG_BODY_LIMIT_INVALID, "config: body limit too large");

    // The longest identifier fits exactly.
    ad::XtsRestConfig exact = make_config();
    exact.order_identifier_max_length = 22;
    auto t = make_translator(clock, exact);
    const auto id = t.order_identifier(d::OrderId{UINT64_MAX});
    check(id.has_value() && id.value() == "TP18446744073709551615" && id.value().size() == 22,
          "config: the largest order ID fits the minimum limit");
    expect_error(t.order_identifier(d::OrderId{0}), E::FIELD_VALUE_INVALID,
                 "identifier: zero order ID");
}

// ---------------------------------------------------------------------------
// Credentials and session
// ---------------------------------------------------------------------------

void test_credentials_and_session()
{
    check(!ad::XtsAppKey::create("").has_value(), "credential: empty refused");
    check(!ad::XtsAppKey::create("a b").has_value(), "credential: space refused");
    check(!ad::XtsSecretKey::create("a\tb").has_value(), "credential: control refused");
    check(!ad::XtsSessionToken::create(std::string(ad::XtsSessionToken::max_size + 1, 'x'))
               .has_value(),
          "token: too long refused");
    check(ad::XtsSessionToken::create(std::string(ad::XtsSessionToken::max_size, 'x')).has_value(),
          "token: maximum size accepted");

    const d::ManualClock clock{t_at(0)};
    auto t = make_translator(clock);

    const auto login = t.session_request(app_key(), secret_key());
    check(login.has_value(), "session: request built");
    const ad::HttpRequest& r = login.value();
    check(r.operation == "session" && r.method == ad::HttpMethod::POST &&
              r.target == base_uri + "/synthetic-session",
          "session: operation, method, and injected target");
    const ad::HttpHeader* ct = header_named(r, "Content-Type");
    check(ct != nullptr && ct->value == "application/json" && r.headers.size() == 1,
          "session: content type only; no authorization header before login");
    check(r.body == R"({"appKey":"<synthetic-app-key>","secretKey":"<synthetic-secret-key>",)"
                    R"("source":"SRC_SYNTH"})",
          "session: body carries the opaque values and the injected source");

    // JSON escaping of credential characters.
    const auto quoted = t.session_request(*ad::XtsAppKey::create("<k\"\\>"), secret_key());
    check(quoted.has_value() &&
              quoted.value().body.find(R"("appKey":"<k\"\\>")") != std::string::npos,
          "session: quote and backslash are escaped");

    // A token from a success response is used in later requests.
    auto parsed = t.parse_session_response(
        ok_response(success_object(R"({"token":"<synthetic-session-token>","userID":"U1"})")));
    check(parsed.has_value(), "session: token parsed from a success response");
    if (parsed.has_value()) {
        const auto book = t.order_book_request(parsed.value());
        const ad::HttpHeader* auth =
            book.has_value() ? header_named(book.value(), "authorization") : nullptr;
        check(auth != nullptr && auth->value == "<synthetic-session-token>",
              "session: the parsed token authorizes the next request");
    }

    expect_error(t.parse_session_response(ad::TransportFailure::NOT_SENT), E::TRANSPORT_NOT_SENT,
                 "session: transport not sent");
    expect_error(t.parse_session_response(ad::TransportFailure::OUTCOME_UNKNOWN),
                 E::TRANSPORT_OUTCOME_UNKNOWN, "session: transport outcome unknown");
    expect_error(t.parse_session_response(status_response(401, success_object(R"({"token":"x"})"))),
                 E::HTTP_STATUS_UNEXPECTED, "session: 401");
    expect_error(t.parse_session_response(ok_response(R"({"type":"error","result":{}})")),
                 E::ENVELOPE_NOT_SUCCESS, "session: error envelope");
    expect_error(t.parse_session_response(ok_response(success_object("{}"))), E::FIELD_MISSING,
                 "session: token missing");
    expect_error(t.parse_session_response(ok_response(success_object(R"({"token":5})"))),
                 E::FIELD_TYPE_MISMATCH, "session: token not a string");
    expect_error(t.parse_session_response(ok_response(success_object(R"({"token":""})"))),
                 E::FIELD_VALUE_INVALID, "session: empty token");
    expect_error(t.parse_session_response(ok_response(success_object(R"({"token":"a b"})"))),
                 E::FIELD_VALUE_INVALID, "session: token with a space");
    expect_error(t.parse_session_response(ok_response(success_object(R"(["x"])"))),
                 E::FIELD_TYPE_MISMATCH, "session: result not an object");
    expect_error(t.parse_session_response(ok_response(R"({"result":{"token":"x"}})")),
                 E::FIELD_MISSING, "session: envelope type missing");

    // Error values carry no text from the input: every error name is fixed.
    for (std::uint8_t v = 0; v < ad::xts_rest_error_count; ++v) {
        const std::string_view name = ad::to_string(static_cast<E>(v));
        check(name.find("synthetic") == std::string_view::npos &&
                  name.find('<') == std::string_view::npos,
              "errors: fixed names only (" + std::string{name} + ")");
    }
}

// ---------------------------------------------------------------------------
// Placement
// ---------------------------------------------------------------------------

void test_place_order_request()
{
    const d::ManualClock clock{t_at(0)};
    auto t = make_translator(clock);

    const auto limit = t.place_order_request(buy_limit(7), session_token());
    check(limit.has_value(), "place: limit request built");
    const ad::HttpRequest& r = limit.value();
    check(r.operation == "place_order" && r.method == ad::HttpMethod::POST &&
              r.target == base_uri + "/synthetic-place",
          "place: operation, method, and injected target");
    const ad::HttpHeader* auth = header_named(r, "authorization");
    check(auth != nullptr && auth->value == "<synthetic-session-token>" && r.headers.size() == 2,
          "place: session token in the authorization header");
    check(r.body == R"({"exchangeSegment":"SEG_SYNTH","exchangeInstrumentID":424242,)"
                    R"("productType":"PROD_SYNTH","orderType":"LIMIT","orderSide":"BUY",)"
                    R"("timeInForce":"DAY","disclosedQuantity":0,"orderQuantity":100,)"
                    R"("limitPrice":100.0000,"stopPrice":0,"orderUniqueIdentifier":"TP7"})",
          "place: limit body");

    const auto market =
        t.place_order_request(make_request(8, terms(102, d::Side::SELL, 25, d::OrderType::MARKET,
                                                    std::nullopt, d::TimeInForce::IOC)),
                              session_token());
    check(market.has_value() &&
              market.value().body ==
                  R"({"exchangeSegment":"SEG_SYNTH","exchangeInstrumentID":515151,)"
                  R"("productType":"PROD_SYNTH","orderType":"MARKET","orderSide":"SELL",)"
                  R"("timeInForce":"IOC","disclosedQuantity":0,"orderQuantity":25,)"
                  R"("limitPrice":0,"stopPrice":0,"orderUniqueIdentifier":"TP8"})",
          "place: market body");

    // Determinism: the same request gives the same bytes.
    const auto again = t.place_order_request(buy_limit(7), session_token());
    check(again.has_value() && again.value() == r, "place: deterministic");

    expect_error(
        t.place_order_request(make_request(9, terms(103, d::Side::BUY, 1, d::OrderType::LIMIT,
                                                    d::Price::from_units(1), d::TimeInForce::DAY)),
                              session_token()),
        E::INSTRUMENT_UNMAPPED, "place: unmapped instrument");
    expect_error(
        t.place_order_request(make_request(10, terms(101, d::Side::BUY, 1, d::OrderType::LIMIT,
                                                     d::Price::from_units(1), d::TimeInForce::GTC)),
                              session_token()),
        E::TIME_IN_FORCE_UNSUPPORTED, "place: GTC has no hypothesis");
    expect_error(
        t.place_order_request(make_request(11, terms(101, d::Side::BUY, 1, d::OrderType::LIMIT,
                                                     d::Price::from_units(0), d::TimeInForce::DAY)),
                              session_token()),
        E::ORDER_TERMS_UNSUPPORTED, "place: zero limit price");
    expect_error(t.place_order_request(
                     make_request(12, terms(101, d::Side::BUY, 1, d::OrderType::LIMIT,
                                            d::Price::from_units(-5), d::TimeInForce::DAY)),
                     session_token()),
                 E::ORDER_TERMS_UNSUPPORTED, "place: negative limit price");
}

void expect_place(const ad::PlaceOrderResult& got, O outcome, std::optional<E> fault,
                  std::string_view what)
{
    const bool ok = got.outcome == outcome && got.fault == fault &&
                    got.app_order_id.has_value() == (outcome == O::ACCEPTED);
    check(ok, std::string{what} + ": expected " + std::string{ad::to_string(outcome)} + "/" +
                  describe(fault) + ", got " + std::string{ad::to_string(got.outcome)} + "/" +
                  describe(got.fault));
}

// Bodies that are not strict JSON. Each must give BODY_MALFORMED.
std::vector<std::string> malformed_bodies()
{
    std::string deep = R"({"type":"success","result":{"AppOrderID":5,"x":)";
    for (int i = 0; i < 15; ++i) {
        deep += "[";
    }
    for (int i = 0; i < 15; ++i) {
        deep += "]";
    }
    deep += "}}";
    return {
        "",
        " ",
        "{",
        R"({"type":"success","result":{"AppOrderID":5}})" + std::string{"x"},
        R"({"type":"success","result":{"AppOrderID":5,}})",
        R"({"type":"success","type":"success","result":{"AppOrderID":5}})",
        R"({'type':'success'})",
        R"({"type":"success","result":{"AppOrderID":05}})",
        R"({"type":"success","result":{"AppOrderID":NaN}})",
        R"({"type":"success","result":{"AppOrderID":+5}})",
        R"({"type":"success","result":{"AppOrderID":5.}})",
        R"({"type":"success","result":{"AppOrderID":1e}})",
        R"({"type":"success","result":{"AppOrderID":5},"note":"a)" + std::string{"\x01"} + R"("})",
        R"({"type":"success","result":{"AppOrderID":5},"note":"\q"})",
        R"({"type":"success","result":{"AppOrderID":5},"note":"\ud800"})",
        R"({"type":"success","result":{"AppOrderID":5},"note":"\udc00"})",
        R"({"type":"success","result":{"AppOrderID":5},"note":"\u12g4"})",
        R"({"type":"success","result":{"AppOrderID":5},"note":")" + std::string{"\xC3\x28"} +
            R"("})",
        R"({"type":"success","result":{"AppOrderID":5},"note":")" + std::string{"\xED\xA0\x80"} +
            R"("})",
        R"({"type":"success","result":{"AppOrderID":5},"note":"unterminated})",
        R"({"type":"success","result":{"AppOrderID":tru}})",
        R"({"type":"success" "result":{"AppOrderID":5}})",
        R"([1,2)",
        deep,
    };
}

void test_place_order_response()
{
    d::ManualClock clock{t_at(0)};
    auto t = make_translator(clock);
    const d::OrderId id{7};

    clock.set_time(t_at(10));
    const auto accepted = t.parse_place_order_response(
        id,
        ok_response(success_object(R"({"AppOrderID":1200012345,"OrderUniqueIdentifier":"TP7"})")));
    expect_place(accepted, O::ACCEPTED, std::nullopt, "place response: accepted with echo");
    check(accepted.app_order_id == ext("1200012345") && accepted.observed_at == t_at(10),
          "place response: venue order ID and observation time");
    expect_place(
        t.parse_place_order_response(id, ok_response(success_object(R"({"AppOrderID":9})"))),
        O::ACCEPTED, std::nullopt, "place response: accepted without echo");

    // Only the transport can say "not sent".
    const auto not_sent = t.parse_place_order_response(id, ad::TransportFailure::NOT_SENT);
    expect_place(not_sent, O::NOT_SENT, E::TRANSPORT_NOT_SENT,
                 "place response: transport not sent");
    check(not_sent.observed_at == t_at(10), "place response: not sent is observed");
    expect_place(t.parse_place_order_response(id, ad::TransportFailure::OUTCOME_UNKNOWN),
                 O::OUTCOME_UNKNOWN, E::TRANSPORT_OUTCOME_UNKNOWN,
                 "place response: timeout or disconnect after send");

    // Every HTTP status except the success status is OUTCOME_UNKNOWN, never
    // "rejected" or "not sent" (spec section 5.1).
    for (const std::uint16_t status :
         {std::uint16_t{201}, std::uint16_t{204}, std::uint16_t{400}, std::uint16_t{401},
          std::uint16_t{403}, std::uint16_t{404}, std::uint16_t{409}, std::uint16_t{429},
          std::uint16_t{500}, std::uint16_t{502}, std::uint16_t{503}}) {
        expect_place(t.parse_place_order_response(
                         id, status_response(status, success_object(R"({"AppOrderID":9})"))),
                     O::OUTCOME_UNKNOWN, E::HTTP_STATUS_UNEXPECTED,
                     "place response: HTTP " + std::to_string(status));
    }
    expect_place(t.parse_place_order_response(
                     id, ok_response(R"({"type":"error","code":"e","result":{"AppOrderID":9}})")),
                 O::OUTCOME_UNKNOWN, E::ENVELOPE_NOT_SUCCESS,
                 "place response: error envelope is not a reject (Q10, XTS-24)");
    expect_place(t.parse_place_order_response(id, ok_response(R"({"type":"success"})")),
                 O::OUTCOME_UNKNOWN, E::FIELD_MISSING, "place response: result missing");
    expect_place(t.parse_place_order_response(id, ok_response(success_object("{}"))),
                 O::OUTCOME_UNKNOWN, E::FIELD_MISSING, "place response: AppOrderID missing");
    for (const std::string value : {"true", "null", "[9]", "{}"}) {
        expect_place(t.parse_place_order_response(
                         id, ok_response(success_object(R"({"AppOrderID":)" + value + "}"))),
                     O::OUTCOME_UNKNOWN, E::FIELD_TYPE_MISMATCH,
                     "place response: AppOrderID " + value);
    }
    for (const std::string number :
         {"0", "-1", "1.5", "1e3", "18446744073709551616",
          // The string form (change log 1.160; TPLAT-087): canonical decimal
          // digits only.
          "\"\"", "\"0\"", "\"09\"", "\"-9\"", "\"+9\"", "\" 9\"", "\"9 \"", "\"9.0\"", "\"9e0\"",
          "\"9a\"", "\"\\u0039\\u0000\"", "\"18446744073709551616\"", "\"\\u0661\""}) {
        expect_place(t.parse_place_order_response(
                         id, ok_response(success_object(R"({"AppOrderID":)" + number + "}"))),
                     O::OUTCOME_UNKNOWN, E::FIELD_VALUE_INVALID,
                     "place response: AppOrderID " + number);
    }
    expect_place(t.parse_place_order_response(
                     id, ok_response(success_object(R"({"AppOrderID":18446744073709551615})"))),
                 O::ACCEPTED, std::nullopt, "place response: largest AppOrderID");
    // Both forms of one venue order ID give the same canonical text.
    for (const auto& [json, want] : std::initializer_list<std::pair<const char*, const char*>>{
             {"\"9\"", "9"},
             {"\"1210926889\"", "1210926889"},
             {"\"18001251480000037744\"", "18001251480000037744"},
             {"\"18446744073709551615\"", "18446744073709551615"},
             {"\"\\u0039\"", "9"},
         }) {
        const auto got = t.parse_place_order_response(
            id, ok_response(success_object(std::string{R"({"AppOrderID":)"} + json +
                                           R"(,"OrderUniqueIdentifier":"TP7"})")));
        expect_place(got, O::ACCEPTED, std::nullopt,
                     std::string{"place response: string AppOrderID "} + json);
        check(got.app_order_id == ext(want),
              std::string{"place response: canonical text of "} + json);
    }
    {
        const auto number = t.parse_place_order_response(
            id, ok_response(success_object(R"({"AppOrderID":1210926889})")));
        const auto text = t.parse_place_order_response(
            id, ok_response(success_object(R"({"AppOrderID":"1210926889"})")));
        check(number.outcome == O::ACCEPTED && number.app_order_id == text.app_order_id &&
                  number.outcome == text.outcome && number.fault == text.fault,
              "place response: integer and string AppOrderID agree");
    }
    expect_place(
        t.parse_place_order_response(
            id, ok_response(success_object(R"({"AppOrderID":9,"OrderUniqueIdentifier":"TP8"})"))),
        O::OUTCOME_UNKNOWN, E::IDENTIFIER_MISMATCH, "place response: echo of another order");
    expect_place(
        t.parse_place_order_response(
            id, ok_response(success_object(R"({"AppOrderID":9,"OrderUniqueIdentifier":7})"))),
        O::OUTCOME_UNKNOWN, E::FIELD_TYPE_MISMATCH, "place response: echo not a string");
    expect_place(t.parse_place_order_response(id, ok_response(R"(["success"])")),
                 O::OUTCOME_UNKNOWN, E::FIELD_TYPE_MISMATCH, "place response: root not an object");

    for (const std::string& body : malformed_bodies()) {
        expect_place(t.parse_place_order_response(id, ok_response(body)), O::OUTCOME_UNKNOWN,
                     E::BODY_MALFORMED, "place response: malformed body [" + body + "]");
    }

    // Nesting at the limit is read; members that are not read are ignored.
    std::string at_limit = R"({"type":"success","result":{"AppOrderID":5,"x":)";
    for (int i = 0; i < 14; ++i) {
        at_limit += "[";
    }
    for (int i = 0; i < 14; ++i) {
        at_limit += "]";
    }
    at_limit += R"(,"y":{"z":[true,false,null,-0.5e+3,"é😀\/"]}}})";
    expect_place(t.parse_place_order_response(id, ok_response(at_limit)), O::ACCEPTED, std::nullopt,
                 "place response: nesting at the limit and every JSON type");

    // Size limit.
    ad::XtsRestConfig small = make_config();
    small.max_body_bytes = 16;
    auto tiny = make_translator(clock, small);
    expect_place(
        tiny.parse_place_order_response(id, ok_response(success_object(R"({"AppOrderID":9})"))),
        O::OUTCOME_UNKNOWN, E::BODY_TOO_LARGE, "place response: body over the limit");
}

// ---------------------------------------------------------------------------
// Cancellation
// ---------------------------------------------------------------------------

void test_cancel_order()
{
    d::ManualClock clock{t_at(0)};
    auto t = make_translator(clock);

    const auto cancel = t.cancel_order_request(d::OrderId{7}, ext("1200012345"), session_token());
    check(cancel.has_value(), "cancel: request built");
    const ad::HttpRequest& r = cancel.value();
    check(r.operation == "cancel_order" && r.method == ad::HttpMethod::DELETE_ &&
              r.target ==
                  base_uri + "/synthetic-cancel?appOrderID=1200012345&orderUniqueIdentifier=TP7" &&
              r.body.empty(),
          "cancel: operation, method, injected target, and query");
    const ad::HttpHeader* auth = header_named(r, "authorization");
    check(auth != nullptr && auth->value == "<synthetic-session-token>" && r.headers.size() == 1,
          "cancel: session token only");

    expect_error(t.cancel_order_request(d::OrderId{7}, ext("12&x=1"), session_token()),
                 E::FIELD_VALUE_INVALID, "cancel: venue order ID not a decimal");
    expect_error(t.cancel_order_request(d::OrderId{7}, ext("012"), session_token()),
                 E::FIELD_VALUE_INVALID, "cancel: venue order ID with a leading zero");
    expect_error(t.cancel_order_request(d::OrderId{0}, ext("12"), session_token()),
                 E::FIELD_VALUE_INVALID, "cancel: invalid client order ID");

    clock.set_time(t_at(20));
    const auto ok = t.parse_cancel_order_response(
        ext("1200012345"), ok_response(success_object(R"({"AppOrderID":1200012345})")));
    check(ok.outcome == O::ACCEPTED && !ok.fault && ok.observed_at == t_at(20),
          "cancel response: accepted (a request accepted, not a cancel confirmed)");
    const auto other = t.parse_cancel_order_response(
        ext("1200012345"), ok_response(success_object(R"({"AppOrderID":1200012346})")));
    check(other.outcome == O::OUTCOME_UNKNOWN && other.fault == E::IDENTIFIER_MISMATCH,
          "cancel response: another order's ID");
    // The echo may be a string (change log 1.160; TPLAT-087): equal to the
    // integer form of the same ID, whichever form the placement used.
    const auto echo_text = t.parse_cancel_order_response(
        ext("1200012345"), ok_response(success_object(R"({"AppOrderID":"1200012345"})")));
    check(echo_text.outcome == O::ACCEPTED && !echo_text.fault,
          "cancel response: string echo equals the integer ID");
    const auto echo_long = t.parse_cancel_order_response(
        ext("18001251480000037744"),
        ok_response(success_object(R"({"AppOrderID":"18001251480000037744"})")));
    check(echo_long.outcome == O::ACCEPTED, "cancel response: 20-digit string echo");
    const auto echo_other = t.parse_cancel_order_response(
        ext("1200012345"), ok_response(success_object(R"({"AppOrderID":"1200012346"})")));
    check(echo_other.outcome == O::OUTCOME_UNKNOWN && echo_other.fault == E::IDENTIFIER_MISMATCH,
          "cancel response: string echo of another order's ID");
    const auto echo_padded = t.parse_cancel_order_response(
        ext("1200012345"), ok_response(success_object(R"({"AppOrderID":"01200012345"})")));
    check(echo_padded.outcome == O::OUTCOME_UNKNOWN && echo_padded.fault == E::FIELD_VALUE_INVALID,
          "cancel response: zero-padded string echo is invalid");
    {
        // A placement answered with a string ID can be cancelled with it.
        const auto placed = t.parse_place_order_response(
            d::OrderId{7}, ok_response(success_object(R"({"AppOrderID":"18001251480000037744"})")));
        check(placed.app_order_id.has_value(), "cancel: string-ID placement read");
        if (placed.app_order_id) {
            const auto req =
                t.cancel_order_request(d::OrderId{7}, *placed.app_order_id, session_token());
            check(req.has_value() &&
                      req.value().target == base_uri +
                                                "/synthetic-cancel?appOrderID="
                                                "18001251480000037744&orderUniqueIdentifier=TP7",
                  "cancel: request for a string-ID placement");
        }
    }
    const auto ns = t.parse_cancel_order_response(ext("5"), ad::TransportFailure::NOT_SENT);
    check(ns.outcome == O::NOT_SENT && ns.fault == E::TRANSPORT_NOT_SENT,
          "cancel response: transport not sent");
    const auto lost =
        t.parse_cancel_order_response(ext("5"), ad::TransportFailure::OUTCOME_UNKNOWN);
    check(lost.outcome == O::OUTCOME_UNKNOWN && lost.fault == E::TRANSPORT_OUTCOME_UNKNOWN,
          "cancel response: lost after send");
    for (const std::uint16_t status :
         {std::uint16_t{400}, std::uint16_t{404}, std::uint16_t{429}, std::uint16_t{500}}) {
        const auto got = t.parse_cancel_order_response(
            ext("5"), status_response(status, success_object(R"({"AppOrderID":5})")));
        check(got.outcome == O::OUTCOME_UNKNOWN && got.fault == E::HTTP_STATUS_UNEXPECTED,
              "cancel response: HTTP " + std::to_string(status) + " is unknown");
    }
    for (const std::string& body : malformed_bodies()) {
        const auto got = t.parse_cancel_order_response(ext("5"), ok_response(body));
        check(got.outcome == O::OUTCOME_UNKNOWN && got.fault == E::BODY_MALFORMED,
              "cancel response: malformed body [" + body + "]");
    }
    const auto error = t.parse_cancel_order_response(
        ext("5"), ok_response(R"({"type":"error","result":{"AppOrderID":5}})"));
    check(error.outcome == O::OUTCOME_UNKNOWN && error.fault == E::ENVELOPE_NOT_SUCCESS,
          "cancel response: error envelope is not a cancel reject (Q08, XTS-13)");
}

// ---------------------------------------------------------------------------
// Order book
// ---------------------------------------------------------------------------

std::string record(std::string_view app_id, std::string_view identifier, std::string_view status,
                   std::string_view ordered, std::string_view cumulative,
                   std::string_view average = {})
{
    std::string r = R"({"AppOrderID":)" + std::string{app_id} + R"(,"OrderUniqueIdentifier":)" +
                    std::string{identifier} + R"(,"OrderStatus":)" + std::string{status} +
                    R"(,"OrderQuantity":)" + std::string{ordered} + R"(,"CumulativeQuantity":)" +
                    std::string{cumulative};
    if (!average.empty()) {
        r += R"(,"OrderAverageTradedPrice":)" + std::string{average};
    }
    return r + "}";
}

ad::HttpResult book_of(const std::vector<std::string>& records)
{
    std::string array = "[";
    for (std::size_t i = 0; i < records.size(); ++i) {
        array += (i == 0 ? "" : ",") + records[i];
    }
    return ok_response(success_object(array + "]"));
}

void expect_book_error(ad::XtsRestTranslator& t, const std::vector<std::string>& records, E want,
                       std::string_view what)
{
    expect_error(t.parse_order_book_response(book_of(records)), want, what);
}

void test_order_book()
{
    d::ManualClock clock{t_at(0)};
    auto t = make_translator(clock);

    const auto req = t.order_book_request(session_token());
    check(req.has_value() && req.value().operation == "order_book" &&
              req.value().method == ad::HttpMethod::GET &&
              req.value().target == base_uri + "/synthetic-book" && req.value().body.empty(),
          "book: request");

    clock.set_time(t_at(30));
    const auto parsed = t.parse_order_book_response(book_of({
        record("11", R"("TP7")", R"("PartiallyFilled")", "100", "40", R"("99.5")"),
        record("12", R"("TP8")", R"("Filled")", "25", "25", "101.25"),
        record("13", R"("")", R"("New")", "5", "0"),
        record("14", R"("MANUAL-1")", R"("Cancelled")", "5", "0", R"("")"),
    }));
    check(parsed.has_value(), "book: parsed");
    if (parsed.has_value()) {
        const ad::XtsOrderBook& b = parsed.value();
        check(b.as_of == t_at(30) && b.records.size() == 4, "book: as_of and record count");
        const auto a = ad::find_order(b, d::OrderId{7});
        check(a.status == ad::XtsLookupStatus::FOUND && a.record &&
                  a.record->app_order_id == ext("11") &&
                  a.record->venue_state == S::PARTIALLY_FILLED &&
                  a.record->order_quantity == d::Quantity{100} &&
                  a.record->cumulative_quantity == d::Quantity{40} &&
                  a.record->average_price == d::Price::from_units(995'000),
              "book: partial fill record (price as a string)");
        const auto f = ad::find_order(b, d::OrderId{8});
        check(f.status == ad::XtsLookupStatus::FOUND && f.record &&
                  f.record->venue_state == S::FILLED &&
                  f.record->average_price == d::Price::from_units(1'012'500),
              "book: full fill record (price as a number)");
        check(b.records[2].client_order_id == std::nullopt &&
                  b.records[3].client_order_id == std::nullopt && !b.records[2].average_price,
              "book: identifiers not derived here are ghost records");
        const auto missing = ad::find_order(b, d::OrderId{9});
        check(missing.status == ad::XtsLookupStatus::NOT_FOUND && !missing.record,
              "book: an order absent from the book is NOT_FOUND");
    }

    // Every hypothesised status maps to its order state.
    std::uint64_t app = 100;
    for (const ad::XtsStatusMapping& m : ad::xts_order_statuses) {
        const bool filled = m.state == S::FILLED;
        const bool partial = m.state == S::PARTIALLY_FILLED;
        const std::string cumulative = filled ? "10" : (partial ? "4" : "0");
        ++app;
        const auto got = t.parse_order_book_response(book_of({record(
            std::to_string(app), R"("TP)" + std::to_string(app) + "\"",
            "\"" + std::string{m.wire} + "\"", "10", cumulative, filled || partial ? "1" : "")}));
        check(got.has_value() && got.value().records.size() == 1 &&
                  got.value().records[0].venue_state == m.state &&
                  got.value().records[0].client_order_id == d::OrderId{app},
              "book: status " + std::string{m.wire} + " maps to " +
                  std::string{d::to_string(m.state)});
    }

    // Unknown statuses fail closed (case-sensitive; modification statuses
    // have no hypothesis, Q20).
    for (const std::string status : {R"("filled")", R"("FILLED")", R"("Replaced")",
                                     R"("PendingReplace")", R"("")", R"("Open")"}) {
        expect_book_error(t, {record("1", R"("TP1")", status, "10", "0")}, E::STATUS_UNKNOWN,
                          "book: unknown status " + status);
    }
    expect_book_error(t, {record("1", R"("TP1")", "1", "10", "0")}, E::FIELD_TYPE_MISMATCH,
                      "book: status not a string");

    // Inconsistent records.
    expect_book_error(t, {record("1", R"("TP1")", R"("Filled")", "10", "9", "1")},
                      E::RECORD_INCONSISTENT, "book: filled below quantity");
    expect_book_error(t, {record("1", R"("TP1")", R"("New")", "10", "1", "1")},
                      E::RECORD_INCONSISTENT, "book: new with a fill");
    expect_book_error(t, {record("1", R"("TP1")", R"("PartiallyFilled")", "10", "0")},
                      E::RECORD_INCONSISTENT, "book: partial fill without a fill");
    expect_book_error(t, {record("1", R"("TP1")", R"("PartiallyFilled")", "10", "10", "1")},
                      E::RECORD_INCONSISTENT, "book: partial fill complete");
    expect_book_error(t, {record("1", R"("TP1")", R"("Cancelled")", "10", "11", "1")},
                      E::RECORD_INCONSISTENT, "book: cumulative above quantity");
    expect_book_error(t, {record("1", R"("TP1")", R"("Rejected")", "0", "0")},
                      E::RECORD_INCONSISTENT, "book: zero quantity");
    expect_book_error(t, {record("1", R"("TP1")", R"("Cancelled")", "10", "10", "1")},
                      E::RECORD_INCONSISTENT, "book: cancelled although fully filled");

    // Prices: required when filled, positive, exact to four places.
    expect_book_error(t, {record("1", R"("TP1")", R"("Filled")", "10", "10")}, E::FIELD_MISSING,
                      "book: fill without an average price");
    for (const std::string price :
         {"0", "-1", R"("abc")", R"("")", "1.23456", "1e2", R"("1.0 ")"}) {
        expect_book_error(t, {record("1", R"("TP1")", R"("Filled")", "10", "10", price)},
                          E::FIELD_VALUE_INVALID, "book: average price " + price);
    }
    expect_book_error(t, {record("1", R"("TP1")", R"("Filled")", "10", "10", "true")},
                      E::FIELD_TYPE_MISMATCH, "book: average price a boolean");

    // Quantities and identifiers.
    for (const std::string qty : {"-1", "1.0", "9223372036854775808", "1e1"}) {
        expect_book_error(t, {record("1", R"("TP1")", R"("New")", qty, "0")},
                          E::FIELD_VALUE_INVALID, "book: order quantity " + qty);
    }
    expect_book_error(t, {record("1", R"("TP1")", R"("New")", R"("10")", "0")},
                      E::FIELD_TYPE_MISMATCH, "book: quantity a string");
    expect_book_error(
        t, {R"({"AppOrderID":1,"OrderStatus":"New","OrderQuantity":1,"CumulativeQuantity":0})"},
        E::FIELD_MISSING, "book: identifier missing");
    expect_book_error(t, {record("1", "null", R"("New")", "1", "0")}, E::FIELD_TYPE_MISMATCH,
                      "book: identifier null");
    expect_book_error(t, {record("0", R"("TP1")", R"("New")", "1", "0")}, E::FIELD_VALUE_INVALID,
                      "book: zero venue order ID");
    expect_book_error(t, {"5"}, E::FIELD_TYPE_MISMATCH, "book: record not an object");

    // String venue order IDs (change log 1.160; TPLAT-087).
    {
        const auto mixed = t.parse_order_book_response(book_of({
            record(R"("18001251480000037744")", R"("TP7")", R"("New")", "1", "0"),
            record("12", R"("TP8")", R"("New")", "1", "0"),
        }));
        check(mixed.has_value() && mixed.value().records.size() == 2 &&
                  mixed.value().records[0].app_order_id == ext("18001251480000037744") &&
                  mixed.value().records[1].app_order_id == ext("12"),
              "book: string and integer venue order IDs in one book");
    }
    for (const std::string app_id : {R"("0")", R"("012")", R"("")", R"("1 ")", R"("-1")"}) {
        expect_book_error(t, {record(app_id, R"("TP1")", R"("New")", "1", "0")},
                          E::FIELD_VALUE_INVALID, "book: venue order ID " + app_id);
    }
    expect_book_error(t, {record("true", R"("TP1")", R"("New")", "1", "0")}, E::FIELD_TYPE_MISMATCH,
                      "book: venue order ID a boolean");
    expect_book_error(t,
                      {record("12", R"("TP1")", R"("New")", "1", "0"),
                       record(R"("12")", R"("TP2")", R"("New")", "1", "0")},
                      E::DUPLICATE_ORDER_RECORD,
                      "book: one venue order ID as integer and as string is a duplicate");
    expect_book_error(t,
                      {record("1", R"("TP1")", R"("New")", "1", "0"),
                       record("1", R"("TP2")", R"("New")", "1", "0")},
                      E::DUPLICATE_ORDER_RECORD, "book: venue order ID twice");
    expect_book_error(t,
                      {record("1", R"("TP1")", R"("New")", "1", "0"),
                       record("2", R"("TP1")", R"("New")", "1", "0")},
                      E::DUPLICATE_ORDER_RECORD, "book: client order twice");
    const auto ghosts = t.parse_order_book_response(book_of({
        record("1", R"("X1")", R"("New")", "1", "0"),
        record("2", R"("X1")", R"("New")", "1", "0"),
    }));
    check(ghosts.has_value() && ghosts.value().records.size() == 2,
          "book: ghost records do not collide on identifier");

    // Identifier derivation is exact.
    for (const std::string id : {R"("TP0")", R"("TP07")", R"("TP")", R"("tp7")", R"("TP7a")",
                                 R"("TP18446744073709551616")", R"("XTP7")", R"("TP-7")"}) {
        const auto got =
            t.parse_order_book_response(book_of({record("1", id, R"("New")", "1", "0")}));
        check(got.has_value() && got.value().records.size() == 1 &&
                  !got.value().records[0].client_order_id,
              "book: " + id + " is not derived by this platform");
    }

    // Unreadable books are errors, never "not found".
    expect_error(t.parse_order_book_response(status_response(404, success_object("[]"))),
                 E::HTTP_STATUS_UNEXPECTED, "book: 404 is not NOT_FOUND");
    expect_error(t.parse_order_book_response(ad::TransportFailure::OUTCOME_UNKNOWN),
                 E::TRANSPORT_OUTCOME_UNKNOWN, "book: transport lost");
    expect_error(t.parse_order_book_response(ad::TransportFailure::NOT_SENT), E::TRANSPORT_NOT_SENT,
                 "book: transport not sent");
    expect_error(t.parse_order_book_response(ok_response(success_object("{}"))),
                 E::FIELD_TYPE_MISMATCH, "book: result not an array");
    expect_error(t.parse_order_book_response(ok_response(R"({"type":"error","result":[]})")),
                 E::ENVELOPE_NOT_SUCCESS, "book: error envelope");
    for (const std::string& body : malformed_bodies()) {
        expect_error(t.parse_order_book_response(ok_response(body)), E::BODY_MALFORMED,
                     "book: malformed body [" + body + "]");
    }
    const auto empty = t.parse_order_book_response(ok_response(success_object("[]")));
    check(empty.has_value() && empty.value().records.empty(), "book: an empty book");
}

// ---------------------------------------------------------------------------
// Clock regression latches
// ---------------------------------------------------------------------------

void test_clock_regression()
{
    d::ManualClock clock{t_at(100)};
    auto t = make_translator(clock);
    const auto first = t.parse_order_book_response(ok_response(success_object("[]")));
    check(first.has_value() && first.value().as_of == t_at(100), "clock: first reading");
    clock.set_time(t_at(100));
    check(t.parse_order_book_response(ok_response(success_object("[]"))).has_value(),
          "clock: equal reading accepted");

    clock.set_time(t_at(99));
    expect_error(t.parse_order_book_response(ok_response(success_object("[]"))),
                 E::CLOCK_REGRESSION, "clock: backward reading");
    check(t.failed(), "clock: the translator latched");
    clock.set_time(t_at(200));
    expect_error(t.parse_order_book_response(ok_response(success_object("[]"))),
                 E::TRANSLATOR_FAILED, "clock: later book fails");
    expect_error(t.session_request(app_key(), secret_key()), E::TRANSLATOR_FAILED,
                 "clock: later login fails");
    expect_error(t.parse_session_response(ok_response(success_object(R"({"token":"x"})"))),
                 E::TRANSLATOR_FAILED, "clock: later token parse fails");
    expect_error(t.place_order_request(buy_limit(), session_token()), E::TRANSLATOR_FAILED,
                 "clock: later placement fails");
    expect_error(t.cancel_order_request(d::OrderId{7}, ext("5"), session_token()),
                 E::TRANSLATOR_FAILED, "clock: later cancel fails");
    expect_error(t.order_book_request(session_token()), E::TRANSLATOR_FAILED,
                 "clock: later book request fails");
    const auto place = t.parse_place_order_response(
        d::OrderId{7}, ok_response(success_object(R"({"AppOrderID":9})")));
    check(place.outcome == O::OUTCOME_UNKNOWN && place.fault == E::TRANSLATOR_FAILED &&
              !place.observed_at,
          "clock: a response after the latch is never accepted");
    const auto not_sent =
        t.parse_place_order_response(d::OrderId{7}, ad::TransportFailure::NOT_SENT);
    check(not_sent.outcome == O::NOT_SENT, "clock: a transport refusal is still not sent");
    const auto cancel =
        t.parse_cancel_order_response(ext("9"), ok_response(success_object(R"({"AppOrderID":9})")));
    check(cancel.outcome == O::OUTCOME_UNKNOWN && cancel.fault == E::TRANSLATOR_FAILED,
          "clock: a cancel response after the latch is unknown");

    // Placement responses also read the clock.
    d::ManualClock c2{t_at(50)};
    auto t2 = make_translator(c2);
    (void)t2.parse_place_order_response(d::OrderId{7}, ad::TransportFailure::OUTCOME_UNKNOWN);
    c2.set_time(t_at(49));
    const auto regressed = t2.parse_place_order_response(
        d::OrderId{7}, ok_response(success_object(R"({"AppOrderID":9})")));
    check(regressed.outcome == O::OUTCOME_UNKNOWN && regressed.fault == E::CLOCK_REGRESSION &&
              t2.failed(),
          "clock: regression during a placement response latches");
}

// ---------------------------------------------------------------------------
// End to end through the mock transport
// ---------------------------------------------------------------------------

void test_mock_transport_flow()
{
    d::ManualClock clock{t_at(0)};
    auto t = make_translator(clock);
    MockHttpTransport transport;
    transport.script(ok_response(success_object(R"({"token":"<synthetic-session-token>"})")));
    transport.script(
        ok_response(success_object(R"({"AppOrderID":555,"OrderUniqueIdentifier":"TP7"})")));
    transport.script(
        ok_response(success_object("[" + record("555", R"("TP7")", R"("New")", "100", "0") + "]")));
    transport.script(ok_response(success_object(R"({"AppOrderID":555})")));

    ad::HttpTransportPort& port = transport;
    const auto login = t.session_request(app_key(), secret_key());
    const auto token = t.parse_session_response(port.send(login.value()));
    check(token.has_value(), "flow: logged in");
    if (!token.has_value()) {
        return;
    }
    const auto place = t.place_order_request(buy_limit(7), token.value());
    const auto placed = t.parse_place_order_response(d::OrderId{7}, port.send(place.value()));
    check(placed.outcome == O::ACCEPTED && placed.app_order_id == ext("555"), "flow: placed");
    const auto book =
        t.parse_order_book_response(port.send(t.order_book_request(token.value()).value()));
    check(book.has_value() && ad::find_order(book.value(), d::OrderId{7}).record &&
              ad::find_order(book.value(), d::OrderId{7}).record->venue_state == S::ACKNOWLEDGED,
          "flow: order acknowledged in the book");
    const auto cancel = t.cancel_order_request(d::OrderId{7}, *placed.app_order_id, token.value());
    const auto cancelled =
        t.parse_cancel_order_response(*placed.app_order_id, port.send(cancel.value()));
    check(cancelled.outcome == O::ACCEPTED, "flow: cancel accepted");

    check(transport.sent().size() == 4, "flow: four requests, all to the mock");
    for (const ad::HttpRequest& r : transport.sent()) {
        check(r.target.rfind(base_uri, 0) == 0, "flow: every target uses the injected base URI");
    }
    // An unscripted call is lost, never answered.
    const auto lost = t.parse_place_order_response(d::OrderId{8}, port.send(place.value()));
    check(lost.outcome == O::OUTCOME_UNKNOWN, "flow: an unanswered send is OUTCOME_UNKNOWN");
}

// ---------------------------------------------------------------------------
// Citations (ADR-0004 E1)
// ---------------------------------------------------------------------------

void test_citations()
{
    std::set<std::string_view> names;
    for (const ad::WireCitation& c : ad::wire_citations) {
        check(!c.name.empty() && names.insert(c.name).second,
              "citation: distinct name " + std::string{c.name});
        check(c.label == "UNCONFIRMED", "citation: " + std::string{c.name} + " is UNCONFIRMED");
        check(!c.open_questions[0].empty() && !c.questionnaire_items[0].empty(),
              "citation: " + std::string{c.name} + " cites a question and an item");
    }
    check(names.size() == ad::wire_citation_count, "citation: count");
    for (const ad::XtsStatusMapping& m : ad::xts_order_statuses) {
        check(names.contains(m.wire), "citation: status " + std::string{m.wire} + " is cited");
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
    "127.0.0.1",
    // Threads and randomness.
    "<thread>", "std::thread", "std::jthread", "<mutex>", "<atomic>", "<future>", "std::async",
    "CreateThread", "_beginthread", "<condition_variable>", "<random>", "rand(", "random_device",
    "mt19937",
    // Debug-only checks.
    "<cassert>", "assert(",
    // No other component, no request creation, no send path.
    "ExecutionRequestIssuer", "ExecutionIssuanceKey", "::issue(", "trading_platform::rms",
    "trading_platform/rms/", "trading_platform/audit/", "trading_platform/execution/",
    "trading_platform/orchestration/", "trading_platform/kill_switch/",
    "trading_platform/reconciliation/", "trading_platform/replay/",
    "trading_platform/observability/", "trading_platform/shadow/", "trading_platform/sandbox/",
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

bool lower_name(std::string_view s)
{
    if (s.empty()) {
        return false;
    }
    for (const char c : s) {
        if (!((c >= 'a' && c <= 'z') || c == '_')) {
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
         {"http://", "https://", "wss://", "ws://", ".com", ".net", ".in/", ".io/"}) {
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
                line == "#include <trading_platform/adapters/http_transport_port.hpp>" ||
                line == "#include <trading_platform/adapters/xts_rest_translator.hpp>";
            check(allowed, "scan: allowed include in " + file.string() + ": " + line);
        } else if (line.rfind("#include \"", 0) == 0) {
            check(false, "scan: no quoted include in " + file.string() + ": " + line);
        }
    }
}

void test_source_scan(const std::filesystem::path& root)
{
    const auto inc = root / "include" / "trading_platform" / "adapters";
    const auto port_header = inc / "http_transport_port.hpp";
    const auto translator_header = inc / "xts_rest_translator.hpp";
    const auto source = root / "src" / "adapter_xts_rest" / "xts_rest_translator.cpp";
    const auto cmake = root / "src" / "adapter_xts_rest" / "CMakeLists.txt";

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

    // Header literals: cited wire names, citation identifiers, the label,
    // enum names, and operation keys only.
    std::set<std::string_view> cited;
    for (const ad::WireCitation& c : ad::wire_citations) {
        cited.insert(c.name);
    }
    for (const std::string& literal : string_literals(read_text(translator_header))) {
        const bool allowed = cited.contains(literal) || citation_id(literal) ||
                             upper_name(literal) || lower_name(literal);
        check(allowed, "scan: header literal is cited or a name: \"" + literal + "\"");
        if (lower_name(literal) && !cited.contains(literal)) {
            const bool operation = literal == ad::xts_operation::session ||
                                   literal == ad::xts_operation::place_order ||
                                   literal == ad::xts_operation::cancel_order ||
                                   literal == ad::xts_operation::order_book;
            check(operation, "scan: lower-case header literal is an operation key: " + literal);
        }
    }
    for (const std::string& literal : string_literals(read_text(port_header))) {
        check(upper_name(literal), "scan: port header literal is an enum name: " + literal);
    }

    // The target links domain_contracts only and no network library.
    const std::string cm = lower(read_text(cmake));
    for (const std::string_view lib :
         {"ws2_32", "wsock32", "winhttp", "wininet", "curl", "httpapi", "websocket", "audit_api",
          "execution_api", "orchestration", "kill_switch", "rms", "xts_sandbox"}) {
        check(cm.find(std::string{"        "} + std::string{lib} + "\n") == std::string::npos,
              "scan: adapter_xts_rest does not link " + std::string{lib});
    }

    // Nothing in production includes the translator or the transport port
    // (only tests use them until a composition root exists, ADR-0004 E2),
    // except the TPLAT-064 composition root (include/.../runner and
    // src/platform_runner; Gate 0 ruling C3), which its own test scans.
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
            check(text.find("adapters/xts_rest_translator.hpp") == std::string::npos &&
                      text.find("adapters/http_transport_port.hpp") == std::string::npos,
                  "scan: no translator or transport include in " + it->path().string());
        }
        check(!ec, "scan: production tree scanned: " + dir.string());
    }
    check(scanned > 30u, "scan: production sources scanned (" + std::to_string(scanned) + ")");

    // This test uses reserved hosts only (ADR-0004 E3; RFC 2606).
    const std::string self = read_text(root / "tests" / "test_xts_rest_translator.cpp");
    std::size_t urls = 0;
    for (std::size_t pos = self.find("://"); pos != std::string::npos;
         pos = self.find("://", pos + 3)) {
        std::size_t end = pos + 3;
        while (end < self.size() && self[end] != '"' && self[end] != '/' && self[end] != ' ') {
            ++end;
        }
        const std::string host = self.substr(pos + 3, end - pos - 3);
        if (host.empty() || host == "\")" || host.front() == '"') {
            continue;  // The scan tokens themselves.
        }
        ++urls;
        check(host.ends_with(".test") || host.ends_with(".invalid") || host.ends_with(".example"),
              "scan: test host is reserved: " + host);
    }
    check(urls >= 1, "scan: the test's base URI was checked");

    // Positive and negative controls.
    check(!findings_in("auto u = \"wss" + std::string{"://"} + "feed.example.com/stream\";\n")
               .empty(),
          "scan: detects a URL (positive control)");
    check(!findings_in("const char* h = \"orders.venue-synthetic.test\";\n").empty(),
          "scan: detects a host name literal (positive control)");
    check(!findings_in("const char* p = \"/v2/orders\";\n").empty(),
          "scan: detects an endpoint path literal (positive control)");
    check(!findings_in("#include <winsock2.h>\n").empty(),
          "scan: detects a network header (positive control)");
    check(!findings_in("#include <chrono>\n").empty(),
          "scan: detects ambient time (positive control)");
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
        std::fprintf(stderr, "usage: xts_rest_translator_test <repository root>\n");
        return 2;
    }
    const std::filesystem::path root{argv[1]};

    test_config();
    test_credentials_and_session();
    test_place_order_request();
    test_place_order_response();
    test_cancel_order();
    test_order_book();
    test_clock_regression();
    test_mock_transport_flow();
    test_citations();
    test_source_scan(root);

#ifdef NDEBUG
    const bool ndebug_defined = true;
#else
    const bool ndebug_defined = false;
#endif
    std::printf("xts_rest_translator_test: %d checks, %d failures (NDEBUG %s)\n", g_checks,
                g_failures, ndebug_defined ? "defined" : "not defined");
    return g_failures == 0 ? 0 : 1;
}
