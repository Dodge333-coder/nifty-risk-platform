// Endpoint parsing and run-time configuration (ADR-0005 H5, H6, H7, H8; spec
// sections 5 and 6.2). Pure tests: no socket, no WinHTTP.

#include "test_support.hpp"

#include <live_transport/endpoint.hpp>
#include <live_transport/transport_config.hpp>

#include <cstdlib>
#include <string>
#include <vector>

using namespace live_transport;
using lt_test::check;

namespace {

std::optional<EndpointError> error_of(std::string_view uri, Scheme scheme)
{
    const EndpointResult r = parse_endpoint(uri, scheme);
    if (const auto* e = std::get_if<EndpointError>(&r)) {
        return *e;
    }
    return std::nullopt;
}

std::optional<ConfigError> rest_error(const ConfigSource& source)
{
    auto r = load_rest_config(source);
    if (const auto* e = std::get_if<ConfigError>(&r)) {
        return *e;
    }
    return std::nullopt;
}

std::optional<ConfigError> stream_error(const ConfigSource& source, std::string_view key)
{
    auto r = load_stream_config(source, key);
    if (const auto* e = std::get_if<ConfigError>(&r)) {
        return *e;
    }
    return std::nullopt;
}

std::optional<ConfigError> dhan_error(const ConfigSource& source)
{
    auto r = load_dhan_vocabulary(source);
    if (const auto* e = std::get_if<ConfigError>(&r)) {
        return *e;
    }
    return std::nullopt;
}

bool is_error(const std::optional<ConfigError>& e, ConfigErrorKind kind, std::string_view key)
{
    return e && e->kind == kind && e->key == key;
}

void test_endpoint_accepts()
{
    const EndpointResult r = parse_endpoint("https://API.Example.com/v1/orders?x=1", Scheme::HTTPS);
    const auto* e = std::get_if<Endpoint>(&r);
    check(e != nullptr, "https URI accepted");
    if (e != nullptr) {
        check(e->scheme == Scheme::HTTPS && e->host == "api.example.com" && e->port == 443 &&
                  e->path_and_query == "/v1/orders?x=1",
              "https URI parts (host lower-cased, default port)");
    }

    const EndpointResult p = parse_endpoint("WSS://stream.example.net:8443", Scheme::WSS);
    const auto* w = std::get_if<Endpoint>(&p);
    check(w != nullptr && w->port == 8443 && w->path_and_query == "/", "wss URI with port, no path");

    const EndpointResult q = parse_endpoint("https://example.org?a=b", Scheme::HTTPS);
    const auto* qe = std::get_if<Endpoint>(&q);
    check(qe != nullptr && qe->path_and_query == "/?a=b", "query without path gets '/'");

    const EndpointResult a = parse_endpoint("https://example.com/x", Scheme::HTTPS);
    const EndpointResult b = parse_endpoint("https://EXAMPLE.com:443/y", Scheme::HTTPS);
    const EndpointResult c = parse_endpoint("https://example.com:444/x", Scheme::HTTPS);
    check(same_origin(std::get<Endpoint>(a), std::get<Endpoint>(b)), "same origin ignores path");
    check(!same_origin(std::get<Endpoint>(a), std::get<Endpoint>(c)), "port changes origin");
}

void test_endpoint_refusals()
{
    // Non-TLS and wrong schemes (H5): refused before anything else happens.
    check(error_of("http://example.com/", Scheme::HTTPS) == EndpointError::SCHEME_NOT_ALLOWED,
          "http refused for REST");
    check(error_of("ws://example.com/", Scheme::WSS) == EndpointError::SCHEME_NOT_ALLOWED,
          "ws refused for streams");
    check(error_of("https://example.com/", Scheme::WSS) == EndpointError::SCHEME_NOT_ALLOWED,
          "https refused where wss is expected");
    check(error_of("wss://example.com/", Scheme::HTTPS) == EndpointError::SCHEME_NOT_ALLOWED,
          "wss refused where https is expected");
    check(error_of("ftp://example.com/", Scheme::HTTPS) == EndpointError::SCHEME_NOT_ALLOWED,
          "ftp refused");

    check(error_of("", Scheme::HTTPS) == EndpointError::EMPTY, "empty");
    check(error_of(std::string(max_uri_length + 1, 'a'), Scheme::HTTPS) == EndpointError::TOO_LONG,
          "too long");
    check(error_of("https://example.com/a b", Scheme::HTTPS) == EndpointError::BAD_CHARACTER,
          "space refused");
    check(error_of("https://example.com/\x7f", Scheme::HTTPS) == EndpointError::BAD_CHARACTER,
          "control byte refused");
    check(error_of("https://example.com/\xc3\xa9", Scheme::HTTPS) == EndpointError::BAD_CHARACTER,
          "non-ASCII refused");
    check(error_of("example.com/x", Scheme::HTTPS) == EndpointError::NO_SCHEME, "relative refused");
    check(error_of("://example.com", Scheme::HTTPS) == EndpointError::NO_SCHEME, "empty scheme");
    check(error_of("https://user@example.com/", Scheme::HTTPS) == EndpointError::USER_INFO,
          "user information refused");
    check(error_of("https://example.com/#top", Scheme::HTTPS) == EndpointError::FRAGMENT,
          "fragment refused");
    check(error_of("https:///x", Scheme::HTTPS) == EndpointError::EMPTY_HOST, "empty host");
    check(error_of("https://:443/x", Scheme::HTTPS) == EndpointError::EMPTY_HOST,
          "empty host with port");
    check(error_of("https://[bad]/", Scheme::HTTPS) == EndpointError::BAD_HOST,
          "address literal refused");
    check(error_of("https://bad_label.example/", Scheme::HTTPS) == EndpointError::BAD_HOST,
          "underscore in host");
    check(error_of("https://-a.example/", Scheme::HTTPS) == EndpointError::BAD_HOST,
          "label starts with '-'");
    check(error_of("https://a..example/", Scheme::HTTPS) == EndpointError::BAD_HOST, "empty label");
    check(error_of("https://example.com./", Scheme::HTTPS) == EndpointError::BAD_HOST,
          "trailing dot");
    check(error_of("https://example.com:0/", Scheme::HTTPS) == EndpointError::BAD_PORT, "port 0");
    check(error_of("https://example.com:65536/", Scheme::HTTPS) == EndpointError::BAD_PORT,
          "port above 65535");
    check(error_of("https://example.com:/", Scheme::HTTPS) == EndpointError::BAD_PORT,
          "empty port");
    check(error_of("https://example.com:44a/", Scheme::HTTPS) == EndpointError::BAD_PORT,
          "non-digit port");
}

void test_query_encoding()
{
    check(percent_encode("a b&c=d/e~f") == "a%20b%26c%3Dd%2Fe~f", "percent encoding");
    std::string path = "/feed";
    append_query_parameter(path, "k", "v 1");
    append_query_parameter(path, "x", "+");
    check(path == "/feed?k=v%201&x=%2B", "query parameters appended");
    std::string with_query = "/feed?v=4";
    append_query_parameter(with_query, "k", "v");
    check(with_query == "/feed?v=4&k=v", "appended after an existing query");
    std::string trailing = "/feed?";
    append_query_parameter(trailing, "k", "v");
    check(trailing == "/feed?k=v", "no separator after a trailing '?'");
}

void test_limit_table()
{
    // Spec section 6.2 values, as ratified.
    const auto spec = [](LimitId id) { return limit_spec(id); };
    check(spec(LimitId::HTTP_SEND_WINDOW_MS).recommended == 500 &&
              spec(LimitId::HTTP_SEND_WINDOW_MS).min == 100 &&
              spec(LimitId::HTTP_SEND_WINDOW_MS).max == 5000,
          "send window 500 [100, 5000]");
    check(spec(LimitId::CONNECT_TIMEOUT_MS).recommended == 1000 &&
              spec(LimitId::CONNECT_TIMEOUT_MS).min == 100 &&
              spec(LimitId::CONNECT_TIMEOUT_MS).max == 3000,
          "connect 1000 [100, 3000]");
    check(spec(LimitId::RESOLVE_TIMEOUT_MS).max == 3000 &&
              spec(LimitId::TLS_HANDSHAKE_TIMEOUT_MS).max == 3000,
          "resolve and TLS ceilings 3000");
    check(spec(LimitId::KEEPALIVE_WINDOW_MS).recommended == 25000 &&
              spec(LimitId::KEEPALIVE_WINDOW_MS).min == 5000 &&
              spec(LimitId::KEEPALIVE_WINDOW_MS).max == 60000,
          "keep-alive 25000 [5000, 60000]");
    check(spec(LimitId::RECONNECT_BASE_MS).recommended == 250 &&
              spec(LimitId::RECONNECT_BASE_MS).min == 100 &&
              spec(LimitId::RECONNECT_BASE_MS).max == 1000,
          "reconnect base 250 [100, 1000]");
    check(spec(LimitId::RECONNECT_CAP_MS).recommended == 5000 &&
              spec(LimitId::RECONNECT_CAP_MS).max == 5000,
          "reconnect cap 5000, ceiling 5000");
    check(spec(LimitId::RECONNECT_ATTEMPTS).recommended == 5 &&
              spec(LimitId::RECONNECT_ATTEMPTS).min == 1 &&
              spec(LimitId::RECONNECT_ATTEMPTS).max == 5,
          "reconnect attempts 5 [1, 5]");
    check(spec(LimitId::RECEIVE_QUEUE_FRAMES).recommended == 4096 &&
              spec(LimitId::RECEIVE_QUEUE_FRAMES).min == 256 &&
              spec(LimitId::RECEIVE_QUEUE_FRAMES).max == 65536,
          "queue 4096 [256, 65536]");
    bool ordered = true;
    for (std::size_t i = 0; i < limit_specs.size(); ++i) {
        const LimitSpec& s = limit_specs[i];
        ordered = ordered && static_cast<std::size_t>(s.id) == i && s.min <= s.recommended &&
                  s.recommended <= s.max && s.key.starts_with("LT_");
    }
    check(ordered, "limit table indexed by id, recommended within range");
}

void test_rest_config()
{
    const MapConfigSource good = lt_test::valid_rest_source();
    auto loaded = load_rest_config(good);
    const auto* config = std::get_if<RestConfig>(&loaded);
    check(config != nullptr, "complete REST configuration loads");
    if (config != nullptr) {
        check(config->base.host == "api.example.com" && config->base.path_and_query == "/v1",
              "REST base endpoint");
        check(config->limits.send_window.count() == 500 && config->limits.receive.count() == 500,
              "REST limits");
        check(!config->proxy, "no proxy unless injected");
        check(limits_valid(config->limits), "loaded REST limits are valid");
    }

    // Every key is required: a missing value never falls back to a default.
    const std::vector<std::string_view> required = {
        key_rest_base_uri,
        limit_spec(LimitId::HTTP_SEND_WINDOW_MS).key,
        limit_spec(LimitId::CONNECT_TIMEOUT_MS).key,
        limit_spec(LimitId::RESOLVE_TIMEOUT_MS).key,
        limit_spec(LimitId::TLS_HANDSHAKE_TIMEOUT_MS).key,
        limit_spec(LimitId::RECEIVE_TIMEOUT_MS).key,
    };
    for (const std::string_view key : required) {
        MapConfigSource s = lt_test::valid_rest_source();
        s.set(std::string{key}, "");
        check(is_error(rest_error(s), ConfigErrorKind::MISSING, key),
              "missing REST key fails closed: " + std::string{key});
    }

    const std::string window{limit_spec(LimitId::HTTP_SEND_WINDOW_MS).key};
    for (const char* bad : {"99", "5001", "4294967296"}) {
        MapConfigSource s = lt_test::valid_rest_source();
        s.set(window, bad);
        check(is_error(rest_error(s), ConfigErrorKind::OUT_OF_RANGE, window) ||
                  is_error(rest_error(s), ConfigErrorKind::NOT_A_NUMBER, window),
              std::string{"send window out of range: "} + bad);
    }
    for (const char* bad : {"+500", " 500", "500ms", "5e2", "-1", "0x1F4"}) {
        MapConfigSource s = lt_test::valid_rest_source();
        s.set(window, bad);
        check(is_error(rest_error(s), ConfigErrorKind::NOT_A_NUMBER, window),
              std::string{"send window not a number: "} + bad);
    }
    {
        MapConfigSource s = lt_test::valid_rest_source();
        s.set(window, "5000");
        auto r = load_rest_config(s);
        check(std::holds_alternative<RestConfig>(r), "send window ceiling 5000 accepted");
        s.set(window, "100");
        s.set(std::string{limit_spec(LimitId::RECEIVE_TIMEOUT_MS).key}, "100");
        auto f = load_rest_config(s);
        check(std::holds_alternative<RestConfig>(f), "send window floor 100 accepted");
    }
    {
        MapConfigSource s = lt_test::valid_rest_source();
        s.set(std::string{limit_spec(LimitId::CONNECT_TIMEOUT_MS).key}, "3001");
        check(is_error(rest_error(s), ConfigErrorKind::OUT_OF_RANGE,
                       limit_spec(LimitId::CONNECT_TIMEOUT_MS).key),
              "connect ceiling 3000");
    }
    {
        MapConfigSource s = lt_test::valid_rest_source();
        s.set(std::string{limit_spec(LimitId::RECEIVE_TIMEOUT_MS).key}, "600");
        check(is_error(rest_error(s), ConfigErrorKind::OUT_OF_RANGE,
                       limit_spec(LimitId::RECEIVE_TIMEOUT_MS).key),
              "receive timeout above the send window refused");
    }
    for (const char* uri : {"http://api.example.com/v1", "https://user@api.example.com/",
                            "https://api.example.com/#x", "api.example.com"}) {
        MapConfigSource s = lt_test::valid_rest_source();
        s.set(std::string{key_rest_base_uri}, uri);
        check(is_error(rest_error(s), ConfigErrorKind::INVALID_VALUE, key_rest_base_uri),
              std::string{"invalid REST base refused: "} + uri);
    }
    {
        MapConfigSource s = lt_test::valid_rest_source();
        s.set(std::string{key_proxy}, "Proxy.Example:8080");
        auto r = load_rest_config(s);
        const auto* c = std::get_if<RestConfig>(&r);
        check(c != nullptr && c->proxy && c->proxy->host == "proxy.example" &&
                  c->proxy->port == 8080,
              "injected proxy accepted");
        for (const char* bad : {"proxy.example", "proxy.example:0", ":8080", "proxy example:80",
                                "proxy.example:99999", ""}) {
            s.set(std::string{key_proxy}, bad);
            check(is_error(rest_error(s), ConfigErrorKind::INVALID_VALUE, key_proxy),
                  std::string{"invalid proxy refused: "} + bad);
        }
    }

    RestLimits limits{std::chrono::milliseconds{500}, std::chrono::milliseconds{1000},
                      std::chrono::milliseconds{1000}, std::chrono::milliseconds{1000},
                      std::chrono::milliseconds{500}};
    check(limits_valid(limits), "limits_valid accepts recommended values");
    limits.send_window = std::chrono::milliseconds{5001};
    check(!limits_valid(limits), "limits_valid refuses send window above 5000");
}

void test_stream_config()
{
    for (const std::string_view key : {key_socketio_uri, key_dhan_feed_uri}) {
        const MapConfigSource good = lt_test::valid_stream_source(key);
        auto loaded = load_stream_config(good, key);
        const auto* config = std::get_if<StreamConfig>(&loaded);
        check(config != nullptr, "complete stream configuration loads: " + std::string{key});
        if (config != nullptr) {
            check(config->uri.scheme == Scheme::WSS && config->uri.host == "stream.example.net" &&
                      config->uri.path_and_query == "/feed?v=4",
                  "stream endpoint");
            check(config->limits.keepalive_window.count() == 25000 &&
                      config->limits.reconnect_base.count() == 250 &&
                      config->limits.reconnect_cap.count() == 5000 &&
                      config->limits.reconnect_attempts == 5 &&
                      config->limits.receive_queue_frames == 4096,
                  "stream limits");
            check(limits_valid(config->limits), "loaded stream limits are valid");
        }
    }

    const std::string_view key = key_socketio_uri;
    {
        MapConfigSource s = lt_test::valid_stream_source(key);
        s.set(std::string{key}, "ws://stream.example.net/feed");
        check(is_error(stream_error(s, key), ConfigErrorKind::INVALID_VALUE, key),
              "non-TLS stream URI refused at start-up");
    }
    {
        MapConfigSource s = lt_test::valid_stream_source(key);
        check(is_error(stream_error(s, "LT_OTHER_URI"), ConfigErrorKind::INVALID_VALUE,
                       "LT_OTHER_URI"),
              "unknown stream URI key refused");
    }
    const std::vector<std::pair<LimitId, const char*>> out_of_range = {
        {LimitId::KEEPALIVE_WINDOW_MS, "4999"},  {LimitId::KEEPALIVE_WINDOW_MS, "60001"},
        {LimitId::RECONNECT_BASE_MS, "99"},      {LimitId::RECONNECT_BASE_MS, "1001"},
        {LimitId::RECONNECT_CAP_MS, "5001"},     {LimitId::RECONNECT_ATTEMPTS, "0"},
        {LimitId::RECONNECT_ATTEMPTS, "6"},      {LimitId::RECEIVE_QUEUE_FRAMES, "255"},
        {LimitId::RECEIVE_QUEUE_FRAMES, "65537"}, {LimitId::RESOLVE_TIMEOUT_MS, "3001"},
        {LimitId::TLS_HANDSHAKE_TIMEOUT_MS, "99"},
    };
    for (const auto& [id, value] : out_of_range) {
        MapConfigSource s = lt_test::valid_stream_source(key);
        s.set(std::string{limit_spec(id).key}, value);
        check(is_error(stream_error(s, key), ConfigErrorKind::OUT_OF_RANGE, limit_spec(id).key),
              std::string{"stream limit out of range: "} + std::string{limit_spec(id).key} + "=" +
                  value);
    }
    {
        MapConfigSource s = lt_test::valid_stream_source(key);
        s.set(std::string{limit_spec(LimitId::RECONNECT_BASE_MS).key}, "1000");
        s.set(std::string{limit_spec(LimitId::RECONNECT_CAP_MS).key}, "999");
        check(is_error(stream_error(s, key), ConfigErrorKind::OUT_OF_RANGE,
                       limit_spec(LimitId::RECONNECT_CAP_MS).key),
              "cap below base refused");
    }
    {
        MapConfigSource s = lt_test::valid_stream_source(key);
        s.set(std::string{limit_spec(LimitId::RECEIVE_QUEUE_FRAMES).key}, "");
        check(is_error(stream_error(s, key), ConfigErrorKind::MISSING,
                       limit_spec(LimitId::RECEIVE_QUEUE_FRAMES).key),
              "missing stream limit fails closed");
    }
}

void test_sources()
{
    const std::vector<std::string_view> args = {"--LT_A=1", "--LT_B=x=y"};
    auto parsed = parse_command_line(args);
    check(parsed && parsed->get("LT_A") == "1" && parsed->get("LT_B") == "x=y",
          "command line parsed");
    const std::vector<std::vector<std::string_view>> bad = {
        {"LT_A=1"}, {"--LT_A"}, {"--OTHER=1"}, {"--LT_A=1", "--LT_A=2"}, {"--LT_A B=1"}, {"--=1"}};
    for (const auto& b : bad) {
        check(!parse_command_line(b), "malformed command line refused");
    }

    MapConfigSource first;
    MapConfigSource second;
    first.set("LT_A", "first");
    second.set("LT_A", "second");
    second.set("LT_B", "second");
    LayeredConfigSource layered{first, second};
    check(layered.get("LT_A") == "first" && layered.get("LT_B") == "second" && !layered.get("LT_C"),
          "command line wins over environment");

    // Environment source: synthetic variable only.
    check(_putenv_s("LT_TEST_SYNTHETIC_LIMIT", "123") == 0, "set synthetic variable");
    EnvironmentConfigSource env;
    check(env.get("LT_TEST_SYNTHETIC_LIMIT") == "123", "environment source reads LT_ keys");
    check(!env.get("PATH"), "environment source refuses keys without the LT_ prefix");
    check(!env.get("LT_TEST_SYNTHETIC_ABSENT"), "absent environment key");
    _putenv_s("LT_TEST_SYNTHETIC_LIMIT", "");
}

void test_dhan_vocabulary()
{
    const MapConfigSource good = lt_test::synthetic_dhan_source();
    auto loaded = load_dhan_vocabulary(good);
    const auto* v = std::get_if<DhanVocabulary>(&loaded);
    check(v != nullptr, "complete synthetic vocabulary loads");
    if (v != nullptr) {
        check(v->auth_token_parameter == "tk" && v->code_quote == 12 && v->batch_max == 2 &&
                  v->security_id_format == SecurityIdFormat::STRING &&
                  v->segment_names.size() == 2 && v->segment_names.at(2) == "SEG_B",
              "vocabulary values");
    }

    const std::vector<std::string_view> keys = {
        key_dhan_auth_token_parameter,  key_dhan_auth_client_parameter, key_dhan_code_ticker,
        key_dhan_code_quote,            key_dhan_code_full,             key_dhan_field_request_code,
        key_dhan_field_instrument_count, key_dhan_field_instrument_list,
        key_dhan_field_exchange_segment, key_dhan_field_security_id,     key_dhan_security_id_format,
        key_dhan_batch_max,             key_dhan_segments};
    for (const std::string_view key : keys) {
        MapConfigSource s = lt_test::synthetic_dhan_source();
        s.set(std::string{key}, "");
        check(is_error(dhan_error(s), ConfigErrorKind::MISSING, key),
              "missing vocabulary key fails closed: " + std::string{key});
    }

    auto invalid = [](std::string_view key, const char* value) {
        MapConfigSource s = lt_test::synthetic_dhan_source();
        s.set(std::string{key}, value);
        return dhan_error(s);
    };
    check(is_error(invalid(key_dhan_field_security_id, "s id"), ConfigErrorKind::INVALID_VALUE,
                   key_dhan_field_security_id),
          "field name must be an identifier");
    check(is_error(invalid(key_dhan_field_security_id, "rc"), ConfigErrorKind::INVALID_VALUE,
                   key_dhan_field_request_code),
          "field names must be distinct");
    check(is_error(invalid(key_dhan_code_full, "11"), ConfigErrorKind::INVALID_VALUE,
                   key_dhan_code_ticker),
          "request codes must be distinct");
    check(is_error(invalid(key_dhan_code_full, "256"), ConfigErrorKind::OUT_OF_RANGE,
                   key_dhan_code_full),
          "request code above 255");
    check(is_error(invalid(key_dhan_batch_max, "0"), ConfigErrorKind::OUT_OF_RANGE,
                   key_dhan_batch_max),
          "batch of zero refused");
    check(is_error(invalid(key_dhan_security_id_format, "hex"), ConfigErrorKind::INVALID_VALUE,
                   key_dhan_security_id_format),
          "unknown security id format");
    check(is_error(invalid(key_dhan_auth_client_parameter, "tk"), ConfigErrorKind::INVALID_VALUE,
                   key_dhan_auth_token_parameter),
          "auth parameter names must differ");
    for (const char* bad : {"1:SEG_A,", "1:SEG_A,1:SEG_B", "1:SEG_A,2:SEG_A", "256:SEG_A",
                            "SEG_A", "1:", "1:SEG A", ",1:SEG_A"}) {
        check(is_error(invalid(key_dhan_segments, bad), ConfigErrorKind::INVALID_VALUE,
                       key_dhan_segments),
              std::string{"invalid segment map refused: "} + bad);
    }
}

}  // namespace

int main()
{
    test_endpoint_accepts();
    test_endpoint_refusals();
    test_query_encoding();
    test_limit_table();
    test_rest_config();
    test_stream_config();
    test_sources();
    test_dhan_vocabulary();
    return lt_test::finish("test_endpoint_config");
}
