#include <live_transport/xts_md_feed.hpp>

#include <algorithm>
#include <set>

namespace live_transport {

using trading_platform::adapters::HttpHeader;
using trading_platform::adapters::HttpMethod;
using trading_platform::adapters::HttpRequest;
using trading_platform::adapters::HttpResponse;
using trading_platform::adapters::HttpResult;
using trading_platform::adapters::HttpTransportPort;
using trading_platform::adapters::SocketIoFrame;
using trading_platform::adapters::SocketIoFrameKind;
using trading_platform::adapters::SocketIoOpenStatus;
using trading_platform::adapters::SocketIoParameter;
using trading_platform::adapters::SocketIoSubscription;
using trading_platform::adapters::SocketIoTransportPort;
using trading_platform::adapters::TransportFailure;
using std::chrono::milliseconds;

namespace {

constexpr std::uint16_t http_ok = 200;
constexpr milliseconds poll_interval{10};
// Upper bound on frames drained after close(); the queue is bounded far below.
constexpr std::size_t max_drain_frames = 1U << 20;
// Largest instrument id that a JSON number carries exactly (2^53 - 1).
constexpr std::uint64_t max_json_exact_integer = 9007199254740991ULL;
constexpr std::size_t max_event_name_size = 64;

// 1 to `max_digits` decimal digits, nothing else.
std::optional<std::uint64_t> parse_unsigned(std::string_view text, std::size_t max_digits) noexcept
{
    if (text.empty() || text.size() > max_digits) {
        return std::nullopt;
    }
    std::uint64_t value = 0;
    for (const char c : text) {
        if (c < '0' || c > '9') {
            return std::nullopt;
        }
        value = value * 10 + static_cast<std::uint64_t>(c - '0');
    }
    return value;
}

// Splits on `separator`; empty pieces are kept (and refused by the callers).
std::vector<std::string_view> split(std::string_view text, char separator)
{
    std::vector<std::string_view> parts;
    std::size_t start = 0;
    for (;;) {
        const std::size_t at = text.find(separator, start);
        if (at == std::string_view::npos) {
            parts.push_back(text.substr(start));
            return parts;
        }
        parts.push_back(text.substr(start, at - start));
        start = at + 1;
    }
}

DrillError to_drill_error(JsonPathError e) noexcept
{
    switch (e) {
    case JsonPathError::MALFORMED:
        return DrillError::BODY_MALFORMED;
    case JsonPathError::TOO_DEEP:
        return DrillError::BODY_TOO_DEEP;
    case JsonPathError::TOO_LARGE:
        return DrillError::BODY_TOO_LARGE;
    case JsonPathError::NOT_FOUND:
        return DrillError::FIELD_MISSING;
    case JsonPathError::WRONG_TYPE:
        return DrillError::FIELD_TYPE_MISMATCH;
    case JsonPathError::VALUE_INVALID:
        return DrillError::FIELD_VALUE_INVALID;
    case JsonPathError::OUT_OF_MEMORY:
        return DrillError::OUT_OF_MEMORY;
    }
    return DrillError::BODY_MALFORMED;
}

// Overwrites the body and every header value of a response this session owns.
// HttpResult only hands out a const reference, but the object itself is not
// const (it is the session's own local), so writing through it is well
// defined.
void wipe_response(HttpResult& result) noexcept
{
    if (!result.has_response()) {
        return;
    }
    auto& response = const_cast<HttpResponse&>(result.response());
    secure_wipe(response.body);
    for (HttpHeader& header : response.headers) {
        secure_wipe(header.value);
    }
}

void wipe_headers(HttpRequest& request) noexcept
{
    for (HttpHeader& header : request.headers) {
        secure_wipe(header.value);
    }
}

milliseconds elapsed_ms(std::chrono::steady_clock::time_point from,
                        std::chrono::steady_clock::time_point to) noexcept
{
    if (to <= from) {
        return milliseconds{0};
    }
    return std::chrono::duration_cast<milliseconds>(to - from);
}

void append_field(std::string& out, std::string_view name, std::string_view value)
{
    out.push_back(' ');
    out.append(name);
    out.push_back('=');
    out.append(value);
}

void append_field(std::string& out, std::string_view name, std::uint64_t value)
{
    append_field(out, name, std::to_string(value));
}

// ---------------------------------------------------------------------------
// Vocabulary
// ---------------------------------------------------------------------------

ConfigError missing(std::string_view key)
{
    return ConfigError{ConfigErrorKind::MISSING, std::string{key}};
}

ConfigError invalid(std::string_view key)
{
    return ConfigError{ConfigErrorKind::INVALID_VALUE, std::string{key}};
}

std::variant<std::string, ConfigError> read_identifier(const ConfigSource& source,
                                                       std::string_view key)
{
    std::optional<std::string> raw = source.get(key);
    if (!raw || raw->empty()) {
        return missing(key);
    }
    if (!is_protocol_identifier(*raw)) {
        return invalid(key);
    }
    return std::move(*raw);
}

// "a.b.c": 1 to max_json_path_segments protocol identifiers.
std::variant<std::vector<std::string>, ConfigError> read_json_path(const ConfigSource& source,
                                                                   std::string_view key)
{
    const std::optional<std::string> raw = source.get(key);
    if (!raw || raw->empty()) {
        return missing(key);
    }
    const std::vector<std::string_view> parts = split(*raw, '.');
    if (parts.size() > max_json_path_segments) {
        return invalid(key);
    }
    std::vector<std::string> path;
    for (const std::string_view part : parts) {
        if (!is_protocol_identifier(part)) {
            return invalid(key);
        }
        path.emplace_back(part);
    }
    return path;
}

// Optional "name:value,..." (both protocol identifiers), names distinct from
// each other and from `taken`.
std::variant<std::vector<std::pair<std::string, std::string>>, ConfigError>
read_pairs(const ConfigSource& source, std::string_view key, std::size_t max_pairs,
           std::set<std::string, std::less<>> taken)
{
    std::vector<std::pair<std::string, std::string>> out;
    const std::optional<std::string> raw = source.get(key);
    if (!raw) {
        return out;
    }
    const std::vector<std::string_view> pairs = split(*raw, ',');
    if (raw->empty() || pairs.size() > max_pairs) {
        return invalid(key);
    }
    for (const std::string_view pair : pairs) {
        const std::vector<std::string_view> parts = split(pair, ':');
        if (parts.size() != 2 || !is_protocol_identifier(parts[0]) ||
            !is_protocol_identifier(parts[1]) || !taken.emplace(parts[0]).second) {
            return invalid(key);
        }
        out.emplace_back(std::string{parts[0]}, std::string{parts[1]});
    }
    return out;
}

bool valid_event_name(std::string_view name) noexcept
{
    if (name.empty() || name.size() > max_event_name_size) {
        return false;
    }
    for (const char c : name) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                        c == '_' || c == '-';
        if (!ok) {
            return false;
        }
    }
    return true;
}

bool valid_namespace(std::string_view ns) noexcept
{
    if (ns == "/") {
        return true;
    }
    return ns.size() >= 2 && ns.front() == '/' && valid_event_name(ns.substr(1));
}

template <typename T> bool take(std::variant<T, ConfigError>& from, T& to, ConfigError& error)
{
    if (auto* e = std::get_if<ConfigError>(&from)) {
        error = std::move(*e);
        return false;
    }
    to = std::get<T>(std::move(from));
    return true;
}

std::variant<XtsMdVocabulary, ConfigError> load_vocabulary(const ConfigSource& source)
{
    XtsMdVocabulary v;
    ConfigError error{ConfigErrorKind::MISSING, {}};

    auto app = read_identifier(source, key_xmd_app_key_field);
    if (!take(app, v.session.app_key_field, error)) {
        return error;
    }
    auto secret = read_identifier(source, key_xmd_secret_field);
    if (!take(secret, v.session.secret_field, error)) {
        return error;
    }
    if (v.session.secret_field == v.session.app_key_field) {
        return invalid(key_xmd_secret_field);
    }
    auto statics = read_pairs(source, key_xmd_session_static_fields, max_static_fields,
                              {v.session.app_key_field, v.session.secret_field});
    if (!take(statics, v.session.static_fields, error)) {
        return error;
    }
    auto token = read_json_path(source, key_xmd_token_path);
    if (!take(token, v.session.token_path, error)) {
        return error;
    }
    auto user = read_json_path(source, key_xmd_user_path);
    if (!take(user, v.user_path, error)) {
        return error;
    }
    if (v.user_path == v.session.token_path) {
        return invalid(key_xmd_user_path);
    }
    const std::optional<std::string> header = source.get(key_xmd_auth_header);
    if (!header || header->empty()) {
        return missing(key_xmd_auth_header);
    }
    if (!is_header_token(*header)) {
        return invalid(key_xmd_auth_header);
    }
    v.session.auth_header = *header;

    for (const auto& [key, field] :
         {std::pair<std::string_view, std::string*>{key_xmd_instruments_field, &v.instruments_field},
          {key_xmd_segment_field, &v.segment_field},
          {key_xmd_instrument_field, &v.instrument_field},
          {key_xmd_code_field, &v.code_field},
          {key_xmd_socket_token_param, &v.socket_token_param},
          {key_xmd_socket_user_param, &v.socket_user_param}}) {
        auto read = read_identifier(source, key);
        if (!take(read, *field, error)) {
            return error;
        }
    }
    if (v.segment_field == v.instrument_field) {
        return invalid(key_xmd_instrument_field);
    }
    if (v.code_field == v.instruments_field) {
        return invalid(key_xmd_code_field);
    }
    if (v.socket_user_param == v.socket_token_param) {
        return invalid(key_xmd_socket_user_param);
    }
    auto params = read_pairs(source, key_xmd_socket_static_params, max_xmd_static_params,
                             {v.socket_token_param, v.socket_user_param, "EIO", "transport"});
    if (!take(params, v.socket_static_params, error)) {
        return error;
    }

    const std::optional<std::string> ns = source.get(key_xmd_namespace);
    if (!ns || ns->empty()) {
        return missing(key_xmd_namespace);
    }
    if (!valid_namespace(*ns)) {
        return invalid(key_xmd_namespace);
    }
    v.namespace_name = *ns;

    const std::optional<std::string> events = source.get(key_xmd_events);
    if (!events || events->empty()) {
        return missing(key_xmd_events);
    }
    std::set<std::string_view> distinct;
    const std::vector<std::string_view> names = split(*events, ',');
    if (names.size() > max_xmd_events) {
        return invalid(key_xmd_events);
    }
    for (const std::string_view name : names) {
        if (!valid_event_name(name) || !distinct.insert(name).second) {
            return invalid(key_xmd_events);
        }
        v.events.emplace_back(name);
    }

    const std::optional<std::string> eio = source.get(key_xmd_engine_io);
    if (!eio || eio->empty()) {
        return missing(key_xmd_engine_io);
    }
    if (*eio == "3") {
        v.engine_io = EngineIoVersion::V3;
    } else if (*eio == "4") {
        v.engine_io = EngineIoVersion::V4;
    } else {
        return invalid(key_xmd_engine_io);
    }
    return v;
}

}  // namespace

// ---------------------------------------------------------------------------
// Command line
// ---------------------------------------------------------------------------

std::optional<std::vector<XtsMdInstrument>> parse_xts_md_instruments(std::string_view text) noexcept
{
    try {
        const std::vector<std::string_view> items = split(text, ',');
        if (text.empty() || items.size() > max_xmd_instruments) {
            return std::nullopt;
        }
        std::vector<XtsMdInstrument> out;
        for (const std::string_view item : items) {
            const std::vector<std::string_view> parts = split(item, ':');
            if (parts.size() != 2) {
                return std::nullopt;
            }
            const std::optional<std::uint64_t> segment = parse_unsigned(parts[0], 3);
            const std::optional<std::uint64_t> id = parse_unsigned(parts[1], 16);
            if (!segment || *segment > 255 || !id || *id > max_json_exact_integer) {
                return std::nullopt;
            }
            const XtsMdInstrument instrument{static_cast<std::uint32_t>(*segment), *id};
            if (std::find(out.begin(), out.end(), instrument) != out.end()) {
                return std::nullopt;
            }
            out.push_back(instrument);
        }
        return out;
    } catch (...) {
        return std::nullopt;
    }
}

std::optional<std::vector<std::uint16_t>> parse_xts_md_codes(std::string_view text) noexcept
{
    try {
        const std::vector<std::string_view> items = split(text, ',');
        if (text.empty() || items.size() > max_xmd_codes) {
            return std::nullopt;
        }
        std::vector<std::uint16_t> out;
        for (const std::string_view item : items) {
            const std::optional<std::uint64_t> code = parse_unsigned(item, 5);
            if (!code || *code == 0 || *code > 65535) {
                return std::nullopt;
            }
            const auto value = static_cast<std::uint16_t>(*code);
            if (std::find(out.begin(), out.end(), value) != out.end()) {
                return std::nullopt;
            }
            out.push_back(value);
        }
        return out;
    } catch (...) {
        return std::nullopt;
    }
}

std::variant<XtsMdOptions, DrillArgFailure>
parse_xts_md_arguments(std::span<const std::string_view> args) noexcept
{
    try {
        XtsMdOptions o;
        std::set<std::string, std::less<>> seen;
        const std::size_t none = args.size();
        for (std::size_t i = 0; i < args.size(); ++i) {
            const std::string_view arg = args[i];
            const auto refuse = [i](DrillArgError kind, std::string_view flag) {
                return DrillArgFailure{kind, i, flag};
            };

            if (arg == flag_execute_feed) {
                if (o.execute) {
                    return refuse(DrillArgError::DUPLICATE, flag_execute_feed);
                }
                o.execute = true;
                continue;
            }
            if (!arg.starts_with("--")) {
                return refuse(DrillArgError::UNKNOWN_ARGUMENT, {});
            }
            const std::size_t eq = arg.find('=');
            const std::string_view name = arg.substr(0, eq);
            if (name == flag_execute_feed) {
                return refuse(DrillArgError::MALFORMED, flag_execute_feed);
            }

            if (name.starts_with("--LT_")) {
                const std::string_view key = name.substr(2);
                if (eq == std::string_view::npos || !is_protocol_identifier(key)) {
                    return refuse(DrillArgError::MALFORMED, {});
                }
                if (key == key_rest_base_uri || key == key_socketio_uri) {
                    return refuse(DrillArgError::UNKNOWN_ARGUMENT, {});  // Use the named flag.
                }
                if (!seen.emplace(key).second) {
                    return refuse(DrillArgError::DUPLICATE, {});
                }
                o.config.set(std::string{key}, std::string{arg.substr(eq + 1)});
                continue;
            }

            constexpr std::string_view flags[] = {
                flag_xmd_auth_id,     flag_xmd_rest_base_uri, flag_xmd_login_path,
                flag_xmd_subscription_path, flag_xmd_logout_path, flag_xmd_socket_uri,
                flag_xmd_instruments, flag_xmd_codes,         flag_xmd_duration_ms,
                flag_xmd_connect_timeout_ms};
            const auto known = std::find(std::begin(flags), std::end(flags), name);
            if (known == std::end(flags)) {
                return refuse(DrillArgError::UNKNOWN_ARGUMENT, {});
            }
            const std::string_view flag = *known;
            if (eq == std::string_view::npos) {
                return refuse(DrillArgError::MALFORMED, flag);
            }
            if (!seen.emplace(flag).second) {
                return refuse(DrillArgError::DUPLICATE, flag);
            }
            const std::string_view value = arg.substr(eq + 1);
            const auto bad = [&] { return refuse(DrillArgError::INVALID_VALUE, flag); };

            if (flag == flag_xmd_auth_id) {
                if (!is_valid_auth_id(value)) {
                    return bad();
                }
                o.auth_id = std::string{value};
            } else if (flag == flag_xmd_rest_base_uri) {
                // The base must not carry a query: the paths are appended to it.
                if (!std::holds_alternative<Endpoint>(parse_endpoint(value, Scheme::HTTPS)) ||
                    value.find('?') != std::string_view::npos) {
                    return bad();
                }
                o.rest_base_uri = std::string{value};
                o.config.set(std::string{key_rest_base_uri}, std::string{value});
            } else if (flag == flag_xmd_login_path || flag == flag_xmd_subscription_path ||
                       flag == flag_xmd_logout_path) {
                if (!is_valid_drill_path(value)) {
                    return bad();
                }
                std::optional<std::string>& target = flag == flag_xmd_login_path ? o.login_path
                                                      : flag == flag_xmd_logout_path
                                                          ? o.logout_path
                                                          : o.subscription_path;
                target = std::string{value};
            } else if (flag == flag_xmd_socket_uri) {
                // Connection parameters are added by the transport, not here.
                if (!std::holds_alternative<Endpoint>(parse_endpoint(value, Scheme::WSS)) ||
                    value.find('?') != std::string_view::npos) {
                    return bad();
                }
                o.socket_uri = std::string{value};
                o.config.set(std::string{key_socketio_uri}, std::string{value});
            } else if (flag == flag_xmd_instruments) {
                std::optional<std::vector<XtsMdInstrument>> instruments =
                    parse_xts_md_instruments(value);
                if (!instruments) {
                    return bad();
                }
                o.instruments = std::move(*instruments);
            } else if (flag == flag_xmd_codes) {
                std::optional<std::vector<std::uint16_t>> codes = parse_xts_md_codes(value);
                if (!codes) {
                    return bad();
                }
                o.codes = std::move(*codes);
            } else {
                const bool duration = flag == flag_xmd_duration_ms;
                const milliseconds low = duration ? min_xmd_duration : min_xmd_connect_timeout;
                const milliseconds high = duration ? max_xmd_duration : max_xmd_connect_timeout;
                const std::optional<std::uint64_t> ms = parse_unsigned(value, 10);
                if (!ms || *ms < static_cast<std::uint64_t>(low.count()) ||
                    *ms > static_cast<std::uint64_t>(high.count())) {
                    return bad();
                }
                (duration ? o.duration : o.connect_timeout) = milliseconds{static_cast<long long>(*ms)};
            }
        }

        const std::pair<bool, std::string_view> required[] = {
            {o.rest_base_uri.has_value(), flag_xmd_rest_base_uri},
            {o.login_path.has_value(), flag_xmd_login_path},
            {o.subscription_path.has_value(), flag_xmd_subscription_path},
            {o.logout_path.has_value(), flag_xmd_logout_path},
            {o.socket_uri.has_value(), flag_xmd_socket_uri},
            {!o.instruments.empty(), flag_xmd_instruments},
            {!o.codes.empty(), flag_xmd_codes},
        };
        for (const auto& [present, flag] : required) {
            if (!present) {
                return DrillArgFailure{DrillArgError::INCOMPLETE, none, flag};
            }
        }
        return o;
    } catch (...) {
        return DrillArgFailure{DrillArgError::OUT_OF_MEMORY, args.size(), {}};
    }
}

std::optional<DrillGuardRefusal> check_xts_md_guard(const XtsMdOptions& options) noexcept
{
    if (!options.execute) {
        return DrillGuardRefusal::EXECUTE_FLAG_MISSING;
    }
    if (!options.auth_id || !is_valid_auth_id(*options.auth_id)) {
        return DrillGuardRefusal::AUTH_ID_MISSING;
    }
    return std::nullopt;
}

std::variant<XtsMdVocabulary, ConfigError> load_xts_md_vocabulary(const ConfigSource& source) noexcept
{
    try {
        return load_vocabulary(source);
    } catch (...) {
        return ConfigError{ConfigErrorKind::OUT_OF_MEMORY, {}};
    }
}

// ---------------------------------------------------------------------------
// Report
// ---------------------------------------------------------------------------

std::string_view to_string(XtsMdStep v) noexcept
{
    switch (v) {
    case XtsMdStep::LOGIN:
        return "LOGIN";
    case XtsMdStep::CONNECT:
        return "CONNECT";
    case XtsMdStep::SUBSCRIBE:
        return "SUBSCRIBE";
    case XtsMdStep::STREAM:
        return "STREAM";
    case XtsMdStep::UNSUBSCRIBE:
        return "UNSUBSCRIBE";
    case XtsMdStep::LOGOUT:
        return "LOGOUT";
    }
    return "INVALID";
}

std::string XtsMdStepReport::render() const
{
    std::string line = "xts_md";
    append_field(line, "step", to_string(step));
    append_field(line, "result", to_string(result));
    if (error) {
        append_field(line, "error", to_string(*error));
    }
    if (http_status) {
        append_field(line, "http_status", static_cast<std::uint64_t>(*http_status));
    }
    if (latency) {
        append_field(line, "latency_ms", static_cast<std::uint64_t>(latency->count()));
    }
    if (codes_tried) {
        append_field(line, "codes_ok", static_cast<std::uint64_t>(codes_ok.value_or(0)));
        append_field(line, "codes_tried", static_cast<std::uint64_t>(*codes_tried));
    }
    if (stream) {
        append_field(line, "connected", stream->connected);
        append_field(line, "events", stream->events);
        append_field(line, "binary_events", stream->events_with_attachments);
        append_field(line, "attachments", stream->attachments);
        append_field(line, "attachment_bytes", stream->attachment_bytes);
        append_field(line, "heartbeats", stream->heartbeats);
        append_field(line, "disconnects", stream->disconnects);
    }
    return line;
}

bool XtsMdReport::passed() const noexcept
{
    if (steps.size() != 6) {
        return false;
    }
    for (const XtsMdStepReport& step : steps) {
        if (step.result != DrillStepResult::PASS) {
            return false;
        }
    }
    return true;
}

std::string XtsMdReport::render_summary() const
{
    std::size_t failed = 0;
    std::size_t skipped = 0;
    for (const XtsMdStepReport& step : steps) {
        failed += step.result == DrillStepResult::FAIL ? 1 : 0;
        skipped += step.result == DrillStepResult::SKIPPED ? 1 : 0;
    }
    std::string line = "xts_md";
    append_field(line, "summary", passed() ? "PASS" : "FAIL");
    append_field(line, "steps", static_cast<std::uint64_t>(steps.size()));
    append_field(line, "failed", static_cast<std::uint64_t>(failed));
    append_field(line, "skipped", static_cast<std::uint64_t>(skipped));
    return line;
}

// ---------------------------------------------------------------------------
// Session
// ---------------------------------------------------------------------------

namespace {

XtsMdStepReport step_report(XtsMdStep step, DrillStepResult result)
{
    return XtsMdStepReport{step, result, {}, {}, {}, {}, {}, {}};
}

XtsMdStepReport skipped(XtsMdStep step)
{
    XtsMdStepReport r = step_report(step, DrillStepResult::SKIPPED);
    r.error = DrillError::PREREQUISITE_FAILED;
    return r;
}

void tally(XtsMdStreamCounts& counts, const SocketIoFrame& frame) noexcept
{
    switch (frame.kind) {
    case SocketIoFrameKind::CONNECTED:
        ++counts.connected;
        break;
    case SocketIoFrameKind::EVENT:
        ++counts.events;
        if (!frame.attachments.empty()) {
            ++counts.events_with_attachments;
        }
        counts.attachments += frame.attachments.size();
        for (const auto& attachment : frame.attachments) {
            counts.attachment_bytes += attachment.size();
        }
        break;
    case SocketIoFrameKind::HEARTBEAT:
        ++counts.heartbeats;
        break;
    case SocketIoFrameKind::DISCONNECTED:
        ++counts.disconnects;
        break;
    }
}

// Sends one request carrying the token in the vocabulary's header, then
// wipes the header. `body` is not secret.
HttpResult send_with_token(HttpTransportPort& rest, const XtsMdVocabulary& vocabulary,
                           std::string_view operation, HttpMethod method, std::string_view target,
                           std::string body, std::string_view token, DrillClock& clock,
                           milliseconds& latency)
{
    HttpRequest request{std::string{operation}, method, std::string{target}, {}, std::move(body)};
    try {
        if (!request.body.empty()) {
            request.headers.push_back(HttpHeader{"Content-Type", "application/json"});
        }
        // The token goes straight into the header's reserved buffer.
        HttpHeader& header = request.headers.emplace_back();
        header.name = vocabulary.session.auth_header;
        header.value.reserve(token.size());
        header.value.append(token);
        const auto start = clock.now();
        HttpResult result = rest.send(request);
        latency = elapsed_ms(start, clock.now());
        wipe_headers(request);
        return result;
    } catch (...) {
        wipe_headers(request);
        throw;
    }
}

}  // namespace

std::string XtsMdFeed::compose_subscription_body(const XtsMdVocabulary& vocabulary,
                                                 std::span<const XtsMdInstrument> instruments,
                                                 std::uint16_t code)
{
    // Names are protocol identifiers and values are numbers: no escaping.
    std::string b = "{\"";
    b.append(vocabulary.instruments_field);
    b.append("\":[");
    for (std::size_t i = 0; i < instruments.size(); ++i) {
        if (i != 0) {
            b.push_back(',');
        }
        b.append("{\"");
        b.append(vocabulary.segment_field);
        b.append("\":");
        b.append(std::to_string(instruments[i].segment));
        b.append(",\"");
        b.append(vocabulary.instrument_field);
        b.append("\":");
        b.append(std::to_string(instruments[i].instrument));
        b.push_back('}');
    }
    b.append("],\"");
    b.append(vocabulary.code_field);
    b.append("\":");
    b.append(std::to_string(code));
    b.push_back('}');
    return b;
}

std::optional<SocketIoSubscription>
XtsMdFeed::compose_stream_subscription(const XtsMdVocabulary& vocabulary, const Credential& token,
                                       const Credential& user) noexcept
{
    SocketIoSubscription s;
    try {
        s.namespace_name = vocabulary.namespace_name;
        s.events = vocabulary.events;
        s.parameters.reserve(2 + vocabulary.socket_static_params.size());
        for (const auto& [name, credential] :
             {std::pair<const std::string*, const Credential*>{&vocabulary.socket_token_param, &token},
              {&vocabulary.socket_user_param, &user}}) {
            SocketIoParameter& p = s.parameters.emplace_back();
            p.name = *name;
            const std::string_view value = CredentialAccess::view(*credential);
            p.value.reserve(value.size());
            p.value.append(value);
        }
        for (const auto& [name, value] : vocabulary.socket_static_params) {
            s.parameters.push_back(SocketIoParameter{name, value});
        }
        return s;
    } catch (...) {
        for (SocketIoParameter& p : s.parameters) {
            secure_wipe(p.value);
        }
        return std::nullopt;
    }
}

XtsMdStepReport XtsMdFeed::login(const XtsMdPlan& plan, HttpTransportPort& rest,
                                 const DrillRestCredentials& credentials, DrillClock& clock,
                                 std::optional<Credential>& token,
                                 std::optional<Credential>& user) noexcept
{
    XtsMdStepReport report = step_report(XtsMdStep::LOGIN, DrillStepResult::FAIL);
    HttpRequest request{{}, HttpMethod::POST, {}, {}, {}};
    try {
        std::optional<SecretString> body =
            HandshakeDrill::compose_session_body(plan.vocabulary.session, credentials);
        if (!body) {
            report.error = DrillError::REQUEST_COMPOSITION_FAILED;
            return report;
        }
        request.operation = std::string{xmd_operation_login};
        request.target = plan.login_target;
        request.headers.push_back(HttpHeader{"Content-Type", "application/json"});
        request.body.reserve(body->view().size());
        request.body.append(body->view());

        const auto start = clock.now();
        HttpResult result = rest.send(request);
        report.latency = elapsed_ms(start, clock.now());
        secure_wipe(request.body);

        if (!result.has_response()) {
            report.error = result.failure() == TransportFailure::NOT_SENT
                               ? DrillError::TRANSPORT_NOT_SENT
                               : DrillError::TRANSPORT_OUTCOME_UNKNOWN;
            return report;
        }
        report.http_status = result.response().status;
        if (result.response().status != http_ok) {
            wipe_response(result);
            report.error = DrillError::HTTP_STATUS_UNEXPECTED;
            return report;
        }
        auto taken_token =
            json_take_credential(result.response().body, plan.vocabulary.session.token_path);
        auto taken_user = json_take_credential(result.response().body, plan.vocabulary.user_path);
        wipe_response(result);
        if (const auto* e = std::get_if<JsonPathError>(&taken_token)) {
            report.error = to_drill_error(*e);
            return report;
        }
        if (const auto* e = std::get_if<JsonPathError>(&taken_user)) {
            report.error = to_drill_error(*e);
            return report;
        }
        token.emplace(std::get<Credential>(std::move(taken_token)));
        user.emplace(std::get<Credential>(std::move(taken_user)));
        report.result = DrillStepResult::PASS;
        return report;
    } catch (...) {
        secure_wipe(request.body);
        report.result = DrillStepResult::FAIL;
        report.error = DrillError::OUT_OF_MEMORY;
        return report;
    }
}

XtsMdStepReport XtsMdFeed::connect(const XtsMdPlan& plan, SocketIoTransportPort& stream,
                                   const Credential& token, const Credential& user,
                                   DrillClock& clock, XtsMdStreamCounts& counts) noexcept
{
    XtsMdStepReport report = step_report(XtsMdStep::CONNECT, DrillStepResult::FAIL);
    std::optional<SocketIoSubscription> subscription =
        compose_stream_subscription(plan.vocabulary, token, user);
    if (!subscription) {
        report.error = DrillError::REQUEST_COMPOSITION_FAILED;
        return report;
    }
    const SocketIoOpenStatus status = stream.open(*subscription);
    for (SocketIoParameter& p : subscription->parameters) {
        secure_wipe(p.value);
    }
    if (status != SocketIoOpenStatus::STARTED) {
        report.error = DrillError::FEED_NOT_STARTED;
        return report;
    }
    const auto start = clock.now();
    const auto deadline = start + plan.connect_timeout;
    for (;;) {
        if (std::optional<SocketIoFrame> frame = stream.poll()) {
            tally(counts, *frame);
            if (frame->kind == SocketIoFrameKind::CONNECTED) {
                report.latency = elapsed_ms(start, clock.now());
                report.result = DrillStepResult::PASS;
                return report;
            }
            continue;
        }
        const auto now = clock.now();
        if (now >= deadline) {
            break;
        }
        const milliseconds remaining = std::chrono::duration_cast<milliseconds>(deadline - now);
        clock.sleep_for(std::clamp(remaining, milliseconds{1}, poll_interval));
    }
    report.latency = elapsed_ms(start, clock.now());
    report.error = DrillError::FEED_NOT_CONNECTED;
    return report;
}

XtsMdStepReport XtsMdFeed::subscription(XtsMdStep step, const XtsMdPlan& plan,
                                        HttpTransportPort& rest, const Credential& token,
                                        std::span<const std::uint16_t> codes, DrillClock& clock,
                                        std::vector<std::uint16_t>& succeeded) noexcept
{
    XtsMdStepReport report = step_report(step, DrillStepResult::FAIL);
    const HttpMethod method = step == XtsMdStep::SUBSCRIBE ? HttpMethod::POST : HttpMethod::PUT;
    const std::string_view operation =
        step == XtsMdStep::SUBSCRIBE ? xmd_operation_subscribe : xmd_operation_unsubscribe;
    std::uint32_t ok = 0;
    milliseconds total{0};
    try {
        for (const std::uint16_t code : codes) {
            milliseconds latency{0};
            HttpResult result = send_with_token(
                rest, plan.vocabulary, operation, method, plan.subscription_target,
                compose_subscription_body(plan.vocabulary, plan.instruments, code),
                CredentialAccess::view(token), clock, latency);
            total += latency;
            std::optional<DrillError> error;
            if (!result.has_response()) {
                error = result.failure() == TransportFailure::NOT_SENT
                            ? DrillError::TRANSPORT_NOT_SENT
                            : DrillError::TRANSPORT_OUTCOME_UNKNOWN;
            } else {
                if (!report.error) {
                    report.http_status = result.response().status;
                }
                if (result.response().status != http_ok) {
                    error = DrillError::HTTP_STATUS_UNEXPECTED;
                }
            }
            wipe_response(result);
            if (error) {
                if (!report.error) {
                    report.error = error;
                }
                continue;
            }
            ++ok;
            succeeded.push_back(code);
        }
    } catch (...) {
        report.error = DrillError::OUT_OF_MEMORY;
    }
    report.latency = total;
    report.codes_ok = ok;
    report.codes_tried = static_cast<std::uint32_t>(codes.size());
    if (!report.error && ok == codes.size()) {
        report.result = DrillStepResult::PASS;
    }
    return report;
}

XtsMdStepReport XtsMdFeed::stream_for(const XtsMdPlan& plan, SocketIoTransportPort& stream,
                                      DrillClock& clock, XtsMdStreamCounts& counts) noexcept
{
    XtsMdStepReport report = step_report(XtsMdStep::STREAM, DrillStepResult::FAIL);
    const auto start = clock.now();
    const auto deadline = start + plan.duration;
    for (;;) {
        const auto now = clock.now();
        if (now >= deadline) {
            break;
        }
        if (std::optional<SocketIoFrame> frame = stream.poll()) {
            tally(counts, *frame);
            continue;
        }
        const milliseconds remaining = std::chrono::duration_cast<milliseconds>(deadline - now);
        clock.sleep_for(std::clamp(remaining, milliseconds{1}, poll_interval));
    }
    report.latency = elapsed_ms(start, clock.now());
    stream.close();
    for (std::size_t i = 0; i < max_drain_frames; ++i) {
        std::optional<SocketIoFrame> frame = stream.poll();
        if (!frame) {
            break;
        }
        tally(counts, *frame);
    }
    report.stream = counts;
    // A real feed delivers data; one connection and one close are expected.
    if (counts.events_with_attachments == 0) {
        report.error = DrillError::FEED_NOT_CONNECTED;
        return report;
    }
    report.result = DrillStepResult::PASS;
    return report;
}

XtsMdStepReport XtsMdFeed::logout(const XtsMdPlan& plan, HttpTransportPort& rest,
                                  const Credential& token, DrillClock& clock) noexcept
{
    XtsMdStepReport report = step_report(XtsMdStep::LOGOUT, DrillStepResult::FAIL);
    try {
        milliseconds latency{0};
        HttpResult result =
            send_with_token(rest, plan.vocabulary, xmd_operation_logout, HttpMethod::DELETE_,
                            plan.logout_target, {}, CredentialAccess::view(token), clock, latency);
        report.latency = latency;
        if (!result.has_response()) {
            report.error = result.failure() == TransportFailure::NOT_SENT
                               ? DrillError::TRANSPORT_NOT_SENT
                               : DrillError::TRANSPORT_OUTCOME_UNKNOWN;
            return report;
        }
        report.http_status = result.response().status;
        const bool ok = result.response().status == http_ok;
        wipe_response(result);
        if (!ok) {
            report.error = DrillError::HTTP_STATUS_UNEXPECTED;
            return report;
        }
        report.result = DrillStepResult::PASS;
        return report;
    } catch (...) {
        report.error = DrillError::OUT_OF_MEMORY;
        return report;
    }
}

XtsMdReport XtsMdFeed::run(const XtsMdPlan& plan, HttpTransportPort& rest,
                           const DrillRestCredentials& credentials, SocketIoTransportPort& stream,
                           DrillClock& clock) noexcept
{
    XtsMdReport report;
    try {
        report.steps.reserve(6);
        std::optional<Credential> token;
        std::optional<Credential> user;
        report.steps.push_back(login(plan, rest, credentials, clock, token, user));
        if (report.steps.back().result != DrillStepResult::PASS || !token || !user) {
            for (const XtsMdStep step : {XtsMdStep::CONNECT, XtsMdStep::SUBSCRIBE, XtsMdStep::STREAM,
                                         XtsMdStep::UNSUBSCRIBE, XtsMdStep::LOGOUT}) {
                report.steps.push_back(skipped(step));
            }
            return report;
        }

        XtsMdStreamCounts counts;
        report.steps.push_back(connect(plan, stream, *token, *user, clock, counts));
        const bool connected = report.steps.back().result == DrillStepResult::PASS;
        std::vector<std::uint16_t> subscribed;
        if (connected) {
            report.steps.push_back(
                subscription(XtsMdStep::SUBSCRIBE, plan, rest, *token, plan.codes, clock, subscribed));
            if (report.steps.back().result == DrillStepResult::PASS) {
                report.steps.push_back(stream_for(plan, stream, clock, counts));
            } else {
                stream.close();
                report.steps.push_back(skipped(XtsMdStep::STREAM));
            }
        } else {
            stream.close();
            report.steps.push_back(skipped(XtsMdStep::SUBSCRIBE));
            report.steps.push_back(skipped(XtsMdStep::STREAM));
        }
        // Undo what was done, whatever failed on the way.
        if (!subscribed.empty()) {
            std::vector<std::uint16_t> undone;
            report.steps.push_back(
                subscription(XtsMdStep::UNSUBSCRIBE, plan, rest, *token, subscribed, clock, undone));
        } else {
            report.steps.push_back(skipped(XtsMdStep::UNSUBSCRIBE));
        }
        report.steps.push_back(logout(plan, rest, *token, clock));
        return report;
    } catch (...) {
        stream.close();
        return report;  // Fewer than six steps: passed() is false.
    }
}

// ---------------------------------------------------------------------------
// Command-line driver
// ---------------------------------------------------------------------------

std::string_view xts_md_usage() noexcept
{
    return "usage: live_xts_md_feed --execute-feed --auth-id=<gate id>\n"
           "  --rest-base-uri=<https base URI> --login-path=</path> --subscription-path=</path>\n"
           "  --logout-path=</path> --socket-uri=<wss URI>\n"
           "  --instruments=<segment:id[,segment:id...]> --codes=<code[,code...]>\n"
           "  [--duration-ms=<1000..3600000>] [--connect-timeout-ms=<100..60000>]"
           " [--LT_KEY=value ...]\n"
           "Market data only: login, stream, subscribe, count, unsubscribe, logout.\n"
           "Credentials come only from the environment variables XTS_MD_APP_KEY and\n"
           "XTS_MD_SECRET; each is removed once read. Limits (LT_*) and the vocabulary\n"
           "(LT_XMD_*) come from --LT_KEY=value or the environment, with no defaults.\n"
           "Running against a real endpoint needs the TPLAT-088 run gate.";
}

namespace {

std::string refusal(std::string_view what, std::string_view kind)
{
    std::string line = "xts_md refused:";
    append_field(line, what, kind);
    return line;
}

int config_failure(XtsMdEnvironment& environment, const ConfigError& error)
{
    std::string line = refusal("config_error", to_string(error.kind));
    if (!error.key.empty()) {
        append_field(line, "key", error.key);
    }
    environment.err(line);
    return xts_md_exit_setup_failed;
}

int credential_failure(XtsMdEnvironment& environment, const DrillCredentialFailure& failure)
{
    std::string line = refusal("credential_error", to_string(failure.kind));
    append_field(line, "variable", failure.variable);
    environment.err(line);
    return xts_md_exit_setup_failed;
}

int startup_failure(XtsMdEnvironment& environment, std::string_view transport,
                    const StartupError& error)
{
    std::string line = refusal("startup_error", to_string(error.kind));
    append_field(line, "transport", transport);
    append_field(line, "os_error", static_cast<std::uint64_t>(error.os_error));
    environment.err(line);
    return xts_md_exit_setup_failed;
}

// "<base><path>" must be an https URI of the base origin under the base path.
std::optional<std::string> compose_target(const RestConfig& config, std::string_view base,
                                          std::string_view path)
{
    std::string target{base};
    target.append(path);
    const EndpointResult parsed = parse_endpoint(target, Scheme::HTTPS);
    const auto* endpoint = std::get_if<Endpoint>(&parsed);
    if (endpoint == nullptr || !same_origin(*endpoint, config.base) ||
        !endpoint->path_and_query.starts_with(config.base.path_and_query)) {
        return std::nullopt;
    }
    return target;
}

int run_cli(std::span<const std::string_view> args, XtsMdEnvironment& environment)
{
    auto parsed = parse_xts_md_arguments(args);
    if (const auto* failure = std::get_if<DrillArgFailure>(&parsed)) {
        std::string line = refusal("argument_error", to_string(failure->kind));
        if (failure->argument < args.size()) {
            append_field(line, "argument", static_cast<std::uint64_t>(failure->argument + 1));
        }
        if (!failure->flag.empty()) {
            append_field(line, "flag", failure->flag);
        }
        environment.err(line);
        environment.err(xts_md_usage());
        return xts_md_exit_refused;
    }
    XtsMdOptions& options = std::get<XtsMdOptions>(parsed);
    if (const std::optional<DrillGuardRefusal> refused = check_xts_md_guard(options)) {
        environment.err(refusal("guard", to_string(*refused)));
        environment.err(xts_md_usage());
        return xts_md_exit_refused;
    }

    // Configuration first: no credential is read and no transport is created
    // while any value is wrong.
    const LayeredConfigSource source{options.config, environment.configuration()};
    auto rest_loaded = load_rest_config(source);
    if (const auto* e = std::get_if<ConfigError>(&rest_loaded)) {
        return config_failure(environment, *e);
    }
    const RestConfig rest_config = std::get<RestConfig>(std::move(rest_loaded));
    auto stream_loaded = load_stream_config(source, key_socketio_uri);
    if (const auto* e = std::get_if<ConfigError>(&stream_loaded)) {
        return config_failure(environment, *e);
    }
    const StreamConfig stream_config = std::get<StreamConfig>(std::move(stream_loaded));
    auto vocabulary = load_xts_md_vocabulary(source);
    if (const auto* e = std::get_if<ConfigError>(&vocabulary)) {
        return config_failure(environment, *e);
    }

    XtsMdPlan plan{{}, {}, {}, std::get<XtsMdVocabulary>(std::move(vocabulary)),
                   std::move(options.instruments), std::move(options.codes), options.duration,
                   options.connect_timeout};
    const std::pair<std::string_view, std::string*> targets[] = {
        {flag_xmd_login_path, &plan.login_target},
        {flag_xmd_subscription_path, &plan.subscription_target},
        {flag_xmd_logout_path, &plan.logout_target},
    };
    const std::string* paths[] = {&*options.login_path, &*options.subscription_path,
                                  &*options.logout_path};
    for (std::size_t i = 0; i < std::size(targets); ++i) {
        std::optional<std::string> target =
            compose_target(rest_config, *options.rest_base_uri, *paths[i]);
        if (!target) {
            return config_failure(environment,
                                  ConfigError{ConfigErrorKind::INVALID_VALUE,
                                              std::string{targets[i].first}});
        }
        *targets[i].second = std::move(*target);
    }
    if (!SocketIoProtocol::validate(SocketIoSubscription{plan.vocabulary.namespace_name,
                                                         plan.vocabulary.events, {}})) {
        return config_failure(environment, ConfigError{ConfigErrorKind::INVALID_VALUE,
                                                       std::string{key_xmd_events}});
    }

    auto taken = environment.take_credentials();
    if (const auto* f = std::get_if<DrillCredentialFailure>(&taken)) {
        return credential_failure(environment, *f);
    }
    const DrillRestCredentials credentials = std::get<DrillRestCredentials>(std::move(taken));

    auto rest_made = environment.make_rest_transport(rest_config);
    if (const auto* e = std::get_if<StartupError>(&rest_made)) {
        return startup_failure(environment, "REST", *e);
    }
    std::unique_ptr<HttpTransportPort> rest =
        std::get<std::unique_ptr<HttpTransportPort>>(std::move(rest_made));
    auto stream_made = environment.make_stream_transport(
        stream_config, SocketIoOptions{plan.vocabulary.engine_io, true});
    if (const auto* e = std::get_if<StartupError>(&stream_made)) {
        return startup_failure(environment, "STREAM", *e);
    }
    std::unique_ptr<SocketIoTransportPort> stream =
        std::get<std::unique_ptr<SocketIoTransportPort>>(std::move(stream_made));
    if (!rest || !stream) {
        environment.err("xts_md refused: startup_error=OUT_OF_MEMORY");
        return xts_md_exit_setup_failed;
    }

    const XtsMdReport report = XtsMdFeed::run(plan, *rest, credentials, *stream, environment.clock());
    for (const XtsMdStepReport& step : report.steps) {
        environment.out(step.render());
    }
    environment.out(report.render_summary());
    return report.passed() ? xts_md_exit_pass : xts_md_exit_step_failed;
}

}  // namespace

int run_xts_md_cli(std::span<const std::string_view> args, XtsMdEnvironment& environment) noexcept
{
    try {
        return run_cli(args, environment);
    } catch (...) {
        environment.err("xts_md refused: error=OUT_OF_MEMORY");
        return xts_md_exit_setup_failed;
    }
}

}  // namespace live_transport
