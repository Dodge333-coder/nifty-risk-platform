#include <live_transport/redaction.hpp>

namespace live_transport {

namespace {

bool is_operation_key(std::string_view key) noexcept
{
    if (key.empty() || key.size() > 64) {
        return false;
    }
    for (const char c : key) {
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')) {
            return false;
        }
    }
    return true;
}

bool is_enum_name(std::string_view name) noexcept
{
    if (name.empty() || name.size() > 64) {
        return false;
    }
    for (const char c : name) {
        if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_')) {
            return false;
        }
    }
    return true;
}

template <typename F> void guarded(F&& f) noexcept
{
    try {
        f();
    } catch (...) {
        // Telemetry never fails a transport call; a record that cannot be
        // built loses the field.
    }
}

void append_field(std::string& out, std::string_view key, std::string_view value)
{
    if (!out.empty()) {
        out.push_back(' ');
    }
    out.append(key);
    out.push_back('=');
    out.append(value);
}

}  // namespace

bool is_header_token(std::string_view name) noexcept
{
    if (name.empty() || name.size() > 128) {
        return false;
    }
    constexpr std::string_view specials = "!#$%&'*+-.^_`|~";
    for (const char c : name) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                        specials.find(c) != std::string_view::npos;
        if (!ok) {
            return false;
        }
    }
    return true;
}

TelemetryRecord& TelemetryRecord::operation(std::string_view key) noexcept
{
    guarded([&] { operation_ = is_operation_key(key) ? std::string{key} : std::string{invalid_marker}; });
    return *this;
}

TelemetryRecord& TelemetryRecord::method(trading_platform::adapters::HttpMethod m) noexcept
{
    method_ = m;
    return *this;
}

TelemetryRecord& TelemetryRecord::status(std::uint16_t code) noexcept
{
    status_ = code;
    return *this;
}

TelemetryRecord& TelemetryRecord::failure(std::string_view kind) noexcept
{
    guarded([&] { failure_ = is_enum_name(kind) ? std::string{kind} : std::string{invalid_marker}; });
    return *this;
}

TelemetryRecord& TelemetryRecord::bytes_sent(std::uint64_t n) noexcept
{
    bytes_sent_ = n;
    return *this;
}

TelemetryRecord& TelemetryRecord::bytes_received(std::uint64_t n) noexcept
{
    bytes_received_ = n;
    return *this;
}

TelemetryRecord& TelemetryRecord::duration(std::chrono::milliseconds d) noexcept
{
    duration_ms_ = d.count();
    return *this;
}

TelemetryRecord& TelemetryRecord::connection(std::uint64_t n) noexcept
{
    connection_ = n;
    return *this;
}

TelemetryRecord& TelemetryRecord::attempt(std::uint32_t n) noexcept
{
    attempt_ = n;
    return *this;
}

TelemetryRecord& TelemetryRecord::os_error(std::uint32_t code) noexcept
{
    os_error_ = code;
    return *this;
}

TelemetryRecord& TelemetryRecord::header(std::string_view name) noexcept
{
    guarded([&] {
        if (header_names_.size() < max_header_names) {
            header_names_.push_back(is_header_token(name) ? std::string{name}
                                                          : std::string{invalid_marker});
        }
    });
    return *this;
}

std::string TelemetryRecord::render() const
{
    std::string out;
    if (!operation_.empty()) {
        append_field(out, "operation", operation_);
    }
    if (method_) {
        append_field(out, "method", trading_platform::adapters::to_string(*method_));
    }
    if (status_) {
        append_field(out, "status", std::to_string(*status_));
    }
    if (!failure_.empty()) {
        append_field(out, "failure", failure_);
    }
    if (bytes_sent_) {
        append_field(out, "bytes_sent", std::to_string(*bytes_sent_));
    }
    if (bytes_received_) {
        append_field(out, "bytes_received", std::to_string(*bytes_received_));
    }
    if (duration_ms_) {
        append_field(out, "duration_ms", std::to_string(*duration_ms_));
    }
    if (connection_) {
        append_field(out, "connection", std::to_string(*connection_));
    }
    if (attempt_) {
        append_field(out, "attempt", std::to_string(*attempt_));
    }
    if (os_error_) {
        append_field(out, "os_error", std::to_string(*os_error_));
    }
    for (const std::string& name : header_names_) {
        append_field(out, "header", name + ":" + std::string{redacted_marker});
    }
    return out;
}

std::string redact_header(const trading_platform::adapters::HttpHeader& header)
{
    const std::string name = is_header_token(header.name) ? header.name : std::string{invalid_marker};
    return name + ": " + std::string{redacted_marker};
}

std::string redact_os_error(std::uint32_t code)
{
    return "os_error=" + std::to_string(code);
}

}  // namespace live_transport
