#pragma once

// Endpoint URI parsing and validation (ADR-0005 H5, H8).
//
// Every endpoint is injected at run time and validated here before any
// connection: an absolute URI with the expected TLS scheme (https for REST,
// wss for streams), a non-empty host name, no user information, and no
// fragment. Anything else is refused, so a non-TLS scheme can never reach the
// network stack. No host name, path, or address is written in this
// repository; tests use RFC 2606 reserved names only.
//
// Pure functions: no I/O, no clock reads. Nothing here throws.

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <variant>

namespace live_transport {

enum class Scheme : std::uint8_t {
    HTTPS = 0,
    WSS = 1,
};

std::string_view to_string(Scheme v) noexcept;

// Why a URI was refused. Numeric values may be reported.
enum class EndpointError : std::uint8_t {
    EMPTY = 0,
    TOO_LONG = 1,
    BAD_CHARACTER = 2,       // Not printable, non-space ASCII.
    NO_SCHEME = 3,           // Not an absolute URI.
    SCHEME_NOT_ALLOWED = 4,  // Any scheme other than the expected TLS scheme.
    EMPTY_HOST = 5,
    USER_INFO = 6,
    FRAGMENT = 7,
    BAD_HOST = 8,  // Not a DNS host name (address literals are refused).
    BAD_PORT = 9,
    OUT_OF_MEMORY = 10,
};

std::string_view to_string(EndpointError v) noexcept;

inline constexpr std::size_t max_uri_length = 2048;
inline constexpr std::uint16_t default_tls_port = 443;

struct Endpoint {
    Scheme scheme;
    std::string host;  // Lower case.
    std::uint16_t port;
    std::string path_and_query;  // Starts with '/'.

    friend bool operator==(const Endpoint&, const Endpoint&) = default;
};

using EndpointResult = std::variant<Endpoint, EndpointError>;

// Parses an absolute URI and accepts only the expected scheme.
EndpointResult parse_endpoint(std::string_view uri, Scheme expected) noexcept;

// True if both endpoints have the same scheme, host, and port.
bool same_origin(const Endpoint& a, const Endpoint& b) noexcept;

// True if `host` is a DNS host name: labels of letters, digits, and '-',
// 1 to 63 characters each, 253 characters in total, no trailing dot.
bool is_valid_host_name(std::string_view host) noexcept;

// Percent-encodes every byte other than the RFC 3986 unreserved characters.
std::string percent_encode(std::string_view value);
void append_percent_encoded(std::string& out, std::string_view value);

// Appends `name=value` (both percent-encoded) to a path and query.
void append_query_parameter(std::string& path_and_query, std::string_view name,
                            std::string_view value);

}  // namespace live_transport
