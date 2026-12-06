#pragma once

// Telemetry and log redaction against an allow-list (ADR-0005 H10).
//
// A TelemetryRecord can hold only the allow-listed fields, each as a typed
// value: the operation key, method, status code, failure kind, byte counts,
// duration, connection and attempt numbers, numeric error codes, and header
// names (always rendered as "<name>: <redacted>"). There is no field for a
// header value, a body, a target or query string, a Socket.IO parameter value,
// a feed payload, a subscription, or credential material, so none of them can
// be recorded. Operating-system error text is never fetched: errors are
// reduced to their numeric codes.
//
// Records go to an injected TelemetrySink. This ticket provides no file sink;
// logs, when written, go outside both repositories.
//
// Nothing here throws.

#include <trading_platform/adapters/http_transport_port.hpp>

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace live_transport {

inline constexpr std::string_view redacted_marker = "<redacted>";
inline constexpr std::string_view invalid_marker = "<invalid>";
inline constexpr std::size_t max_header_names = 32;

class TelemetryRecord {
  public:
    // `key` must be 1 to 64 of [a-z0-9_]; anything else is recorded as
    // "<invalid>" (the key is never echoed back).
    TelemetryRecord& operation(std::string_view key) noexcept;
    TelemetryRecord& method(trading_platform::adapters::HttpMethod m) noexcept;
    TelemetryRecord& status(std::uint16_t code) noexcept;
    TelemetryRecord& failure(std::string_view kind) noexcept;  // An enum name; validated.
    TelemetryRecord& bytes_sent(std::uint64_t n) noexcept;
    TelemetryRecord& bytes_received(std::uint64_t n) noexcept;
    TelemetryRecord& duration(std::chrono::milliseconds d) noexcept;
    TelemetryRecord& connection(std::uint64_t n) noexcept;
    TelemetryRecord& attempt(std::uint32_t n) noexcept;
    TelemetryRecord& os_error(std::uint32_t code) noexcept;
    // Records the header's name only; its value is never read.
    TelemetryRecord& header(std::string_view name) noexcept;

    // "key=value" pairs in a fixed order, separated by single spaces.
    [[nodiscard]] std::string render() const;

  private:
    std::string operation_;
    std::optional<trading_platform::adapters::HttpMethod> method_;
    std::optional<std::uint16_t> status_;
    std::string failure_;
    std::optional<std::uint64_t> bytes_sent_;
    std::optional<std::uint64_t> bytes_received_;
    std::optional<long long> duration_ms_;
    std::optional<std::uint64_t> connection_;
    std::optional<std::uint32_t> attempt_;
    std::optional<std::uint32_t> os_error_;
    std::vector<std::string> header_names_;
};

class TelemetrySink {
  public:
    virtual ~TelemetrySink() = default;
    virtual void record(const TelemetryRecord& record) noexcept = 0;

  protected:
    TelemetrySink() = default;
    TelemetrySink(const TelemetrySink&) = default;
    TelemetrySink& operator=(const TelemetrySink&) = default;
};

// "<name>: <redacted>" for an RFC 9110 token name, "<invalid>: <redacted>"
// otherwise.
std::string redact_header(const trading_platform::adapters::HttpHeader& header);

// "os_error=<code>": the numeric code only, never the system message.
std::string redact_os_error(std::uint32_t code);

// True if `name` is an RFC 9110 token (header field name).
bool is_header_token(std::string_view name) noexcept;

}  // namespace live_transport
