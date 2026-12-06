#pragma once

// HTTP transport port (TPLAT-061; ADR-0004 E2, E4).
//
// The only way a REST translation layer reaches a venue. A translation layer
// builds HttpRequest values and reads HttpResponse values; it never opens a
// connection itself. Implementations: in-memory mock transports in tests
// (100% of offline tests). A transport that opens a connection is not
// authorized (ADR-0004 E4): it would be built outside the offline build,
// under its own ADR and human-approved ticket, after TPLAT-044. Only tests and
// a future composition root may provide a transport (ADR-0004 E2).
//
// Every value is opaque to the transport: an operation key, an injected
// target (base URI and path, both from runtime configuration; ADR-0004 E3),
// header and body values, and a status. Nothing here names a host, a path,
// or a credential.
//
// A transport failure says whether the request certainly never left the
// process (NOT_SENT) or might have (OUTCOME_UNKNOWN). Only NOT_SENT may be
// read as "not sent" (broker-adapter spec section 5.1; order-state-machine.md:
// a timeout never implies "not sent").
//
// Header only; no I/O and no clock reads. Not thread-safe.

#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace trading_platform::adapters {

// Numeric values may be reported; never change or reuse them.
enum class HttpMethod : std::uint8_t {
    GET = 0,
    POST = 1,
    PUT = 2,
    DELETE_ = 3,  // Trailing underscore: DELETE is a macro on some platforms.
};

inline constexpr std::uint8_t http_method_count = 4;

constexpr std::string_view to_string(HttpMethod v) noexcept
{
    switch (v) {
    case HttpMethod::GET:
        return "GET";
    case HttpMethod::POST:
        return "POST";
    case HttpMethod::PUT:
        return "PUT";
    case HttpMethod::DELETE_:
        return "DELETE";
    }
    return "INVALID";
}

struct HttpHeader {
    std::string name;
    std::string value;

    friend bool operator==(const HttpHeader&, const HttpHeader&) = default;
};

// One request. `operation` is the translation layer's key for the call (for
// example place_order); `target` is the injected base URI followed by the
// injected path and any query. A request may carry a credential or a session
// token in a header or the body: it is never logged, journaled, or placed in
// error text (ADR-0004 E5).
struct HttpRequest {
    std::string operation;
    HttpMethod method;
    std::string target;
    std::vector<HttpHeader> headers;
    std::string body;

    friend bool operator==(const HttpRequest&, const HttpRequest&) = default;
};

// One response as received: the status code, headers, and body.
struct HttpResponse {
    std::uint16_t status;
    std::vector<HttpHeader> headers;
    std::string body;

    friend bool operator==(const HttpResponse&, const HttpResponse&) = default;
};

// Why no response was received. Numeric values may be reported; never change
// or reuse them.
enum class TransportFailure : std::uint8_t {
    NOT_SENT = 0,         // Refused before any byte left the process.
    OUTCOME_UNKNOWN = 1,  // Timeout, disconnect, or error after the send began.
};

inline constexpr std::uint8_t transport_failure_count = 2;

constexpr std::string_view to_string(TransportFailure v) noexcept
{
    switch (v) {
    case TransportFailure::NOT_SENT:
        return "NOT_SENT";
    case TransportFailure::OUTCOME_UNKNOWN:
        return "OUTCOME_UNKNOWN";
    }
    return "INVALID";
}

// A response, or why there is none. Reading the response of a failure (or the
// failure of a response) is a programming error and aborts in every build
// mode; callers check has_response().
class HttpResult {
  public:
    HttpResult(HttpResponse response) : state_{std::move(response)} {}
    HttpResult(TransportFailure failure) : state_{failure} {}

    bool has_response() const noexcept { return std::holds_alternative<HttpResponse>(state_); }

    const HttpResponse& response() const
    {
        const auto* r = std::get_if<HttpResponse>(&state_);
        if (r == nullptr) {
            std::abort();
        }
        return *r;
    }

    TransportFailure failure() const
    {
        const auto* f = std::get_if<TransportFailure>(&state_);
        if (f == nullptr) {
            std::abort();
        }
        return *f;
    }

  private:
    std::variant<HttpResponse, TransportFailure> state_;
};

// Port implemented by every HTTP transport. Not thread-safe. send() must not
// throw; any failure is a TransportFailure.
class HttpTransportPort {
  public:
    virtual ~HttpTransportPort() = default;

    [[nodiscard]] virtual HttpResult send(const HttpRequest& request) noexcept = 0;

  protected:
    // Copy and move only through a concrete type (no slicing through the port).
    HttpTransportPort() = default;
    HttpTransportPort(const HttpTransportPort&) = default;
    HttpTransportPort(HttpTransportPort&&) = default;
    HttpTransportPort& operator=(const HttpTransportPort&) = default;
    HttpTransportPort& operator=(HttpTransportPort&&) = default;
};

}  // namespace trading_platform::adapters
