#include <live_transport/transport_config.hpp>

#include <windows.h>

#include <set>

namespace live_transport {

namespace {

using std::chrono::milliseconds;

constexpr std::string_view key_prefix = "LT_";

// Parses 1 to 10 decimal digits, nothing else (no sign, no space).
std::optional<std::uint64_t> parse_unsigned(std::string_view text) noexcept
{
    if (text.empty() || text.size() > 10) {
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

// Reads one limit and checks it against its own range.
std::variant<std::uint32_t, ConfigError> read_limit(const ConfigSource& source, LimitId id)
{
    const LimitSpec& spec = limit_spec(id);
    const std::optional<std::string> raw = source.get(spec.key);
    if (!raw || raw->empty()) {
        return ConfigError{ConfigErrorKind::MISSING, std::string{spec.key}};
    }
    const std::optional<std::uint64_t> value = parse_unsigned(*raw);
    if (!value) {
        return ConfigError{ConfigErrorKind::NOT_A_NUMBER, std::string{spec.key}};
    }
    if (*value < spec.min || *value > spec.max) {
        return ConfigError{ConfigErrorKind::OUT_OF_RANGE, std::string{spec.key}};
    }
    return static_cast<std::uint32_t>(*value);
}

// Collects limits in order and stops at the first error.
class LimitReader {
  public:
    explicit LimitReader(const ConfigSource& source) : source_{source} {}

    std::uint32_t read(LimitId id)
    {
        if (error_) {
            return 0;
        }
        auto result = read_limit(source_, id);
        if (const auto* e = std::get_if<ConfigError>(&result)) {
            error_ = *e;
            return 0;
        }
        return std::get<std::uint32_t>(result);
    }

    milliseconds read_ms(LimitId id) { return milliseconds{read(id)}; }

    const std::optional<ConfigError>& error() const { return error_; }

  private:
    const ConfigSource& source_;
    std::optional<ConfigError> error_;
};

bool in_range(milliseconds value, LimitId id) noexcept
{
    const LimitSpec& spec = limit_spec(id);
    return value.count() >= static_cast<long long>(spec.min) &&
           value.count() <= static_cast<long long>(spec.max);
}

bool in_range(std::uint32_t value, LimitId id) noexcept
{
    const LimitSpec& spec = limit_spec(id);
    return value >= spec.min && value <= spec.max;
}

std::variant<std::optional<ProxySetting>, ConfigError> read_proxy(const ConfigSource& source)
{
    const std::optional<std::string> raw = source.get(key_proxy);
    if (!raw) {
        return std::optional<ProxySetting>{};
    }
    const std::string_view text = *raw;
    const std::size_t colon = text.rfind(':');
    if (colon == std::string_view::npos) {
        return ConfigError{ConfigErrorKind::INVALID_VALUE, std::string{key_proxy}};
    }
    const std::string_view host = text.substr(0, colon);
    const std::optional<std::uint64_t> port = parse_unsigned(text.substr(colon + 1));
    if (!is_valid_host_name(host) || !port || *port == 0 || *port > 65535) {
        return ConfigError{ConfigErrorKind::INVALID_VALUE, std::string{key_proxy}};
    }
    std::string lowered;
    for (const char c : host) {
        lowered.push_back((c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c);
    }
    return std::optional<ProxySetting>{ProxySetting{lowered, static_cast<std::uint16_t>(*port)}};
}

std::variant<Endpoint, ConfigError> read_endpoint(const ConfigSource& source,
                                                  std::string_view key, Scheme scheme)
{
    const std::optional<std::string> raw = source.get(key);
    if (!raw || raw->empty()) {
        return ConfigError{ConfigErrorKind::MISSING, std::string{key}};
    }
    EndpointResult parsed = parse_endpoint(*raw, scheme);
    if (auto* e = std::get_if<Endpoint>(&parsed)) {
        return std::move(*e);
    }
    return ConfigError{ConfigErrorKind::INVALID_VALUE, std::string{key}};
}

std::variant<RestConfig, ConfigError> load_rest(const ConfigSource& source)
{
    auto base = read_endpoint(source, key_rest_base_uri, Scheme::HTTPS);
    if (auto* e = std::get_if<ConfigError>(&base)) {
        return *e;
    }
    auto proxy = read_proxy(source);
    if (auto* e = std::get_if<ConfigError>(&proxy)) {
        return *e;
    }
    LimitReader reader{source};
    RestLimits limits{};
    limits.send_window = reader.read_ms(LimitId::HTTP_SEND_WINDOW_MS);
    limits.connect = reader.read_ms(LimitId::CONNECT_TIMEOUT_MS);
    limits.resolve = reader.read_ms(LimitId::RESOLVE_TIMEOUT_MS);
    limits.tls_handshake = reader.read_ms(LimitId::TLS_HANDSHAKE_TIMEOUT_MS);
    limits.receive = reader.read_ms(LimitId::RECEIVE_TIMEOUT_MS);
    if (reader.error()) {
        return *reader.error();
    }
    if (limits.receive > limits.send_window) {
        return ConfigError{ConfigErrorKind::OUT_OF_RANGE,
                           std::string{limit_spec(LimitId::RECEIVE_TIMEOUT_MS).key}};
    }
    return RestConfig{std::get<Endpoint>(std::move(base)),
                      std::get<std::optional<ProxySetting>>(std::move(proxy)), limits};
}

std::variant<StreamConfig, ConfigError> load_stream(const ConfigSource& source,
                                                    std::string_view uri_key)
{
    if (uri_key != key_socketio_uri && uri_key != key_dhan_feed_uri) {
        return ConfigError{ConfigErrorKind::INVALID_VALUE, std::string{uri_key}};
    }
    auto uri = read_endpoint(source, uri_key, Scheme::WSS);
    if (auto* e = std::get_if<ConfigError>(&uri)) {
        return *e;
    }
    auto proxy = read_proxy(source);
    if (auto* e = std::get_if<ConfigError>(&proxy)) {
        return *e;
    }
    LimitReader reader{source};
    StreamLimits limits{};
    limits.connect = reader.read_ms(LimitId::CONNECT_TIMEOUT_MS);
    limits.resolve = reader.read_ms(LimitId::RESOLVE_TIMEOUT_MS);
    limits.tls_handshake = reader.read_ms(LimitId::TLS_HANDSHAKE_TIMEOUT_MS);
    limits.keepalive_window = reader.read_ms(LimitId::KEEPALIVE_WINDOW_MS);
    limits.reconnect_base = reader.read_ms(LimitId::RECONNECT_BASE_MS);
    limits.reconnect_cap = reader.read_ms(LimitId::RECONNECT_CAP_MS);
    limits.reconnect_attempts = reader.read(LimitId::RECONNECT_ATTEMPTS);
    limits.receive_queue_frames = reader.read(LimitId::RECEIVE_QUEUE_FRAMES);
    if (reader.error()) {
        return *reader.error();
    }
    if (limits.reconnect_cap < limits.reconnect_base) {
        return ConfigError{ConfigErrorKind::OUT_OF_RANGE,
                           std::string{limit_spec(LimitId::RECONNECT_CAP_MS).key}};
    }
    return StreamConfig{std::get<Endpoint>(std::move(uri)),
                        std::get<std::optional<ProxySetting>>(std::move(proxy)), limits};
}

std::variant<std::string, ConfigError> read_identifier(const ConfigSource& source,
                                                       std::string_view key)
{
    std::optional<std::string> raw = source.get(key);
    if (!raw || raw->empty()) {
        return ConfigError{ConfigErrorKind::MISSING, std::string{key}};
    }
    if (!is_protocol_identifier(*raw)) {
        return ConfigError{ConfigErrorKind::INVALID_VALUE, std::string{key}};
    }
    return std::move(*raw);
}

std::variant<std::uint32_t, ConfigError> read_number(const ConfigSource& source,
                                                     std::string_view key, std::uint32_t min,
                                                     std::uint32_t max)
{
    const std::optional<std::string> raw = source.get(key);
    if (!raw || raw->empty()) {
        return ConfigError{ConfigErrorKind::MISSING, std::string{key}};
    }
    const std::optional<std::uint64_t> value = parse_unsigned(*raw);
    if (!value) {
        return ConfigError{ConfigErrorKind::NOT_A_NUMBER, std::string{key}};
    }
    if (*value < min || *value > max) {
        return ConfigError{ConfigErrorKind::OUT_OF_RANGE, std::string{key}};
    }
    return static_cast<std::uint32_t>(*value);
}

// "code:NAME,code:NAME"; codes 0..255, unique codes and names.
std::optional<std::map<std::uint8_t, std::string>> parse_segments(std::string_view text)
{
    std::map<std::uint8_t, std::string> out;
    std::set<std::string, std::less<>> names;
    std::size_t start = 0;
    while (start <= text.size()) {
        const std::size_t comma = text.find(',', start);
        const std::string_view item =
            text.substr(start, comma == std::string_view::npos ? std::string_view::npos
                                                               : comma - start);
        const std::size_t colon = item.find(':');
        if (colon == std::string_view::npos) {
            return std::nullopt;
        }
        const std::optional<std::uint64_t> code = parse_unsigned(item.substr(0, colon));
        const std::string_view name = item.substr(colon + 1);
        if (!code || *code > 255 || !is_protocol_identifier(name)) {
            return std::nullopt;
        }
        const auto key = static_cast<std::uint8_t>(*code);
        if (out.count(key) != 0 || names.count(name) != 0) {
            return std::nullopt;
        }
        out.emplace(key, std::string{name});
        names.emplace(name);
        if (comma == std::string_view::npos) {
            break;
        }
        start = comma + 1;
    }
    if (out.empty()) {
        return std::nullopt;
    }
    return out;
}

std::variant<DhanVocabulary, ConfigError> load_dhan(const ConfigSource& source)
{
    DhanVocabulary v{};
    std::optional<ConfigError> error;

    auto take_identifier = [&](std::string_view key, std::string& out) {
        if (error) {
            return;
        }
        auto r = read_identifier(source, key);
        if (auto* e = std::get_if<ConfigError>(&r)) {
            error = *e;
        } else {
            out = std::get<std::string>(std::move(r));
        }
    };
    auto take_code = [&](std::string_view key, std::uint8_t& out) {
        if (error) {
            return;
        }
        auto r = read_number(source, key, 0, 255);
        if (auto* e = std::get_if<ConfigError>(&r)) {
            error = *e;
        } else {
            out = static_cast<std::uint8_t>(std::get<std::uint32_t>(r));
        }
    };

    take_identifier(key_dhan_auth_token_parameter, v.auth_token_parameter);
    take_identifier(key_dhan_auth_client_parameter, v.auth_client_parameter);
    take_code(key_dhan_code_ticker, v.code_ticker);
    take_code(key_dhan_code_quote, v.code_quote);
    take_code(key_dhan_code_full, v.code_full);
    take_identifier(key_dhan_field_request_code, v.field_request_code);
    take_identifier(key_dhan_field_instrument_count, v.field_instrument_count);
    take_identifier(key_dhan_field_instrument_list, v.field_instrument_list);
    take_identifier(key_dhan_field_exchange_segment, v.field_exchange_segment);
    take_identifier(key_dhan_field_security_id, v.field_security_id);
    if (error) {
        return *error;
    }

    const std::optional<std::string> format = source.get(key_dhan_security_id_format);
    if (!format || format->empty()) {
        return ConfigError{ConfigErrorKind::MISSING, std::string{key_dhan_security_id_format}};
    }
    if (*format == "string") {
        v.security_id_format = SecurityIdFormat::STRING;
    } else if (*format == "number") {
        v.security_id_format = SecurityIdFormat::NUMBER;
    } else {
        return ConfigError{ConfigErrorKind::INVALID_VALUE,
                           std::string{key_dhan_security_id_format}};
    }

    auto batch = read_number(source, key_dhan_batch_max, 1, 1000);
    if (auto* e = std::get_if<ConfigError>(&batch)) {
        return *e;
    }
    v.batch_max = std::get<std::uint32_t>(batch);

    const std::optional<std::string> segments = source.get(key_dhan_segments);
    if (!segments || segments->empty()) {
        return ConfigError{ConfigErrorKind::MISSING, std::string{key_dhan_segments}};
    }
    auto parsed = parse_segments(*segments);
    if (!parsed) {
        return ConfigError{ConfigErrorKind::INVALID_VALUE, std::string{key_dhan_segments}};
    }
    v.segment_names = std::move(*parsed);

    // The three request codes and the field names must be distinct.
    if (v.code_ticker == v.code_quote || v.code_ticker == v.code_full ||
        v.code_quote == v.code_full) {
        return ConfigError{ConfigErrorKind::INVALID_VALUE, std::string{key_dhan_code_ticker}};
    }
    const std::set<std::string> fields{v.field_request_code, v.field_instrument_count,
                                       v.field_instrument_list, v.field_exchange_segment,
                                       v.field_security_id};
    if (fields.size() != 5) {
        return ConfigError{ConfigErrorKind::INVALID_VALUE,
                           std::string{key_dhan_field_request_code}};
    }
    if (v.auth_token_parameter == v.auth_client_parameter) {
        return ConfigError{ConfigErrorKind::INVALID_VALUE,
                           std::string{key_dhan_auth_token_parameter}};
    }
    return v;
}

}  // namespace

const LimitSpec& limit_spec(LimitId id) noexcept
{
    return limit_specs[static_cast<std::size_t>(id)];
}

bool limits_valid(const RestLimits& l) noexcept
{
    return in_range(l.send_window, LimitId::HTTP_SEND_WINDOW_MS) &&
           in_range(l.connect, LimitId::CONNECT_TIMEOUT_MS) &&
           in_range(l.resolve, LimitId::RESOLVE_TIMEOUT_MS) &&
           in_range(l.tls_handshake, LimitId::TLS_HANDSHAKE_TIMEOUT_MS) &&
           in_range(l.receive, LimitId::RECEIVE_TIMEOUT_MS) && l.receive <= l.send_window;
}

bool limits_valid(const StreamLimits& l) noexcept
{
    return in_range(l.connect, LimitId::CONNECT_TIMEOUT_MS) &&
           in_range(l.resolve, LimitId::RESOLVE_TIMEOUT_MS) &&
           in_range(l.tls_handshake, LimitId::TLS_HANDSHAKE_TIMEOUT_MS) &&
           in_range(l.keepalive_window, LimitId::KEEPALIVE_WINDOW_MS) &&
           in_range(l.reconnect_base, LimitId::RECONNECT_BASE_MS) &&
           in_range(l.reconnect_cap, LimitId::RECONNECT_CAP_MS) &&
           l.reconnect_cap >= l.reconnect_base &&
           in_range(l.reconnect_attempts, LimitId::RECONNECT_ATTEMPTS) &&
           in_range(l.receive_queue_frames, LimitId::RECEIVE_QUEUE_FRAMES);
}

void MapConfigSource::set(std::string key, std::string value)
{
    values_.insert_or_assign(std::move(key), std::move(value));
}

std::optional<std::string> MapConfigSource::get(std::string_view key) const noexcept
{
    try {
        const auto it = values_.find(key);
        if (it == values_.end()) {
            return std::nullopt;
        }
        return it->second;
    } catch (...) {
        return std::nullopt;
    }
}

std::optional<std::string> EnvironmentConfigSource::get(std::string_view key) const noexcept
{
    try {
        if (!key.starts_with(key_prefix) || !is_protocol_identifier(key)) {
            return std::nullopt;
        }
        const std::string name{key};
        const DWORD needed = GetEnvironmentVariableA(name.c_str(), nullptr, 0);
        if (needed == 0) {
            return std::nullopt;
        }
        std::string value(needed, '\0');
        const DWORD written = GetEnvironmentVariableA(name.c_str(), value.data(), needed);
        if (written == 0 || written >= needed) {
            return std::nullopt;
        }
        value.resize(written);
        return value;
    } catch (...) {
        return std::nullopt;
    }
}

std::optional<std::string> LayeredConfigSource::get(std::string_view key) const noexcept
{
    std::optional<std::string> value = first_.get(key);
    if (value) {
        return value;
    }
    return second_.get(key);
}

std::optional<MapConfigSource> parse_command_line(std::span<const std::string_view> args) noexcept
{
    try {
        MapConfigSource out;
        std::set<std::string, std::less<>> seen;
        for (const std::string_view arg : args) {
            if (!arg.starts_with("--")) {
                return std::nullopt;
            }
            const std::string_view body = arg.substr(2);
            const std::size_t eq = body.find('=');
            if (eq == std::string_view::npos) {
                return std::nullopt;
            }
            const std::string_view key = body.substr(0, eq);
            if (!key.starts_with(key_prefix) || !is_protocol_identifier(key) ||
                seen.count(key) != 0) {
                return std::nullopt;
            }
            seen.emplace(key);
            out.set(std::string{key}, std::string{body.substr(eq + 1)});
        }
        return out;
    } catch (...) {
        return std::nullopt;
    }
}

std::string_view to_string(ConfigErrorKind v) noexcept
{
    switch (v) {
    case ConfigErrorKind::MISSING:
        return "MISSING";
    case ConfigErrorKind::NOT_A_NUMBER:
        return "NOT_A_NUMBER";
    case ConfigErrorKind::OUT_OF_RANGE:
        return "OUT_OF_RANGE";
    case ConfigErrorKind::INVALID_VALUE:
        return "INVALID_VALUE";
    case ConfigErrorKind::OUT_OF_MEMORY:
        return "OUT_OF_MEMORY";
    }
    return "INVALID";
}

std::string_view to_string(StartupErrorKind v) noexcept
{
    switch (v) {
    case StartupErrorKind::INVALID_CONFIGURATION:
        return "INVALID_CONFIGURATION";
    case StartupErrorKind::SESSION_FAILED:
        return "SESSION_FAILED";
    case StartupErrorKind::OPTION_FAILED:
        return "OPTION_FAILED";
    case StartupErrorKind::OUT_OF_MEMORY:
        return "OUT_OF_MEMORY";
    }
    return "INVALID";
}

std::variant<RestConfig, ConfigError> load_rest_config(const ConfigSource& source) noexcept
{
    try {
        return load_rest(source);
    } catch (...) {
        return ConfigError{ConfigErrorKind::OUT_OF_MEMORY, {}};
    }
}

std::variant<StreamConfig, ConfigError> load_stream_config(const ConfigSource& source,
                                                           std::string_view uri_key) noexcept
{
    try {
        return load_stream(source, uri_key);
    } catch (...) {
        return ConfigError{ConfigErrorKind::OUT_OF_MEMORY, {}};
    }
}

bool is_protocol_identifier(std::string_view s) noexcept
{
    if (s.empty() || s.size() > 64) {
        return false;
    }
    for (const char c : s) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                        c == '_';
        if (!ok) {
            return false;
        }
    }
    return true;
}

std::variant<DhanVocabulary, ConfigError> load_dhan_vocabulary(const ConfigSource& source) noexcept
{
    try {
        return load_dhan(source);
    } catch (...) {
        return ConfigError{ConfigErrorKind::OUT_OF_MEMORY, {}};
    }
}

}  // namespace live_transport
