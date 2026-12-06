#include <live_transport/endpoint.hpp>

#include <new>

namespace live_transport {

namespace {

char to_lower_ascii(char c) noexcept
{
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

bool is_alpha(char c) noexcept
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

bool is_digit(char c) noexcept
{
    return c >= '0' && c <= '9';
}

bool is_unreserved(char c) noexcept
{
    return is_alpha(c) || is_digit(c) || c == '-' || c == '.' || c == '_' || c == '~';
}

std::string lower(std::string_view s)
{
    std::string out;
    out.reserve(s.size());
    for (const char c : s) {
        out.push_back(to_lower_ascii(c));
    }
    return out;
}

EndpointResult parse(std::string_view uri, Scheme expected)
{
    if (uri.empty()) {
        return EndpointError::EMPTY;
    }
    if (uri.size() > max_uri_length) {
        return EndpointError::TOO_LONG;
    }
    for (const char c : uri) {
        if (c < '!' || c > '~') {
            return EndpointError::BAD_CHARACTER;
        }
    }

    const std::size_t sep = uri.find("://");
    if (sep == std::string_view::npos || sep == 0 || !is_alpha(uri[0])) {
        return EndpointError::NO_SCHEME;
    }
    for (std::size_t i = 1; i < sep; ++i) {
        const char c = uri[i];
        if (!is_alpha(c) && !is_digit(c) && c != '+' && c != '-' && c != '.') {
            return EndpointError::NO_SCHEME;
        }
    }
    const std::string scheme = lower(uri.substr(0, sep));
    const std::string_view wanted = expected == Scheme::HTTPS ? "https" : "wss";
    if (scheme != wanted) {
        return EndpointError::SCHEME_NOT_ALLOWED;
    }
    if (uri.find('#') != std::string_view::npos) {
        return EndpointError::FRAGMENT;
    }

    const std::string_view rest = uri.substr(sep + 3);
    const std::size_t authority_end = rest.find_first_of("/?");
    const std::string_view authority = rest.substr(0, authority_end);
    const std::string_view tail =
        authority_end == std::string_view::npos ? std::string_view{} : rest.substr(authority_end);

    if (authority.find('@') != std::string_view::npos) {
        return EndpointError::USER_INFO;
    }
    if (authority.empty()) {
        return EndpointError::EMPTY_HOST;
    }
    if (authority.front() == '[') {
        return EndpointError::BAD_HOST;
    }

    std::string_view host = authority;
    std::uint16_t port = default_tls_port;
    const std::size_t colon = authority.rfind(':');
    if (colon != std::string_view::npos) {
        host = authority.substr(0, colon);
        const std::string_view digits = authority.substr(colon + 1);
        if (digits.empty() || digits.size() > 5) {
            return EndpointError::BAD_PORT;
        }
        std::uint32_t value = 0;
        for (const char c : digits) {
            if (!is_digit(c)) {
                return EndpointError::BAD_PORT;
            }
            value = value * 10 + static_cast<std::uint32_t>(c - '0');
        }
        if (value == 0 || value > 65535) {
            return EndpointError::BAD_PORT;
        }
        port = static_cast<std::uint16_t>(value);
    }
    if (host.empty()) {
        return EndpointError::EMPTY_HOST;
    }
    if (!is_valid_host_name(host)) {
        return EndpointError::BAD_HOST;
    }

    std::string path;
    if (tail.empty()) {
        path = "/";
    } else if (tail.front() == '?') {
        path = "/";
        path.append(tail);
    } else {
        path.assign(tail);
    }
    return Endpoint{expected, lower(host), port, std::move(path)};
}

}  // namespace

std::string_view to_string(Scheme v) noexcept
{
    switch (v) {
    case Scheme::HTTPS:
        return "HTTPS";
    case Scheme::WSS:
        return "WSS";
    }
    return "INVALID";
}

std::string_view to_string(EndpointError v) noexcept
{
    switch (v) {
    case EndpointError::EMPTY:
        return "EMPTY";
    case EndpointError::TOO_LONG:
        return "TOO_LONG";
    case EndpointError::BAD_CHARACTER:
        return "BAD_CHARACTER";
    case EndpointError::NO_SCHEME:
        return "NO_SCHEME";
    case EndpointError::SCHEME_NOT_ALLOWED:
        return "SCHEME_NOT_ALLOWED";
    case EndpointError::EMPTY_HOST:
        return "EMPTY_HOST";
    case EndpointError::USER_INFO:
        return "USER_INFO";
    case EndpointError::FRAGMENT:
        return "FRAGMENT";
    case EndpointError::BAD_HOST:
        return "BAD_HOST";
    case EndpointError::BAD_PORT:
        return "BAD_PORT";
    case EndpointError::OUT_OF_MEMORY:
        return "OUT_OF_MEMORY";
    }
    return "INVALID";
}

EndpointResult parse_endpoint(std::string_view uri, Scheme expected) noexcept
{
    try {
        return parse(uri, expected);
    } catch (...) {
        return EndpointError::OUT_OF_MEMORY;
    }
}

bool same_origin(const Endpoint& a, const Endpoint& b) noexcept
{
    return a.scheme == b.scheme && a.host == b.host && a.port == b.port;
}

bool is_valid_host_name(std::string_view host) noexcept
{
    if (host.empty() || host.size() > 253) {
        return false;
    }
    std::size_t label = 0;
    char previous = '.';
    for (const char c : host) {
        if (c == '.') {
            if (label == 0 || previous == '-') {
                return false;
            }
            label = 0;
        } else {
            if (!is_alpha(c) && !is_digit(c) && c != '-') {
                return false;
            }
            if (c == '-' && label == 0) {
                return false;
            }
            if (++label > 63) {
                return false;
            }
        }
        previous = c;
    }
    return label != 0 && previous != '-';
}

void append_percent_encoded(std::string& out, std::string_view value)
{
    static constexpr char hex[] = "0123456789ABCDEF";
    for (const char c : value) {
        if (is_unreserved(c)) {
            out.push_back(c);
        } else {
            const auto byte = static_cast<unsigned char>(c);
            out.push_back('%');
            out.push_back(hex[byte >> 4]);
            out.push_back(hex[byte & 0x0F]);
        }
    }
}

std::string percent_encode(std::string_view value)
{
    std::string out;
    out.reserve(value.size() * 3);
    append_percent_encoded(out, value);
    return out;
}

void append_query_parameter(std::string& path_and_query, std::string_view name,
                            std::string_view value)
{
    // Encoded in place: a credential value never passes through a temporary
    // string that would outlive this call unwiped.
    path_and_query.reserve(path_and_query.size() + 2 + 3 * (name.size() + value.size()));
    if (path_and_query.find('?') == std::string::npos) {
        path_and_query.push_back('?');
    } else if (path_and_query.back() != '?' && path_and_query.back() != '&') {
        path_and_query.push_back('&');
    }
    append_percent_encoded(path_and_query, name);
    path_and_query.push_back('=');
    append_percent_encoded(path_and_query, value);
}

}  // namespace live_transport
