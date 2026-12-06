#include <live_transport/win_http_rest_transport.hpp>

#include <live_transport/credential.hpp>

#include <windows.h>
#include <winhttp.h>

#include <atomic>
#include <vector>

namespace live_transport {

using trading_platform::adapters::http_method_count;
using trading_platform::adapters::HttpHeader;
using trading_platform::adapters::HttpMethod;
using trading_platform::adapters::HttpRequest;
using trading_platform::adapters::HttpResponse;
using trading_platform::adapters::HttpResult;
using trading_platform::adapters::TransportFailure;

namespace {

constexpr DWORD read_chunk_bytes = 64U * 1024U;
constexpr DWORD error_response_too_large = ERROR_BUFFER_OVERFLOW;

HINTERNET as_handle(void* h) noexcept
{
    return static_cast<HINTERNET>(h);
}

DWORD to_dword_ms(std::chrono::milliseconds ms) noexcept
{
    return static_cast<DWORD>(ms.count());
}

char lower_ascii(char c) noexcept
{
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

bool equals_ignore_case(std::string_view a, std::string_view b) noexcept
{
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (lower_ascii(a[i]) != lower_ascii(b[i])) {
            return false;
        }
    }
    return true;
}

bool header_value_ok(std::string_view v) noexcept
{
    for (const char c : v) {
        if (!(c == '\t' || (c >= ' ' && c <= '~'))) {
            return false;
        }
    }
    return true;
}

// Framing and hop-by-hop headers are WinHTTP's; a caller may not set them.
bool reserved_header(std::string_view name) noexcept
{
    constexpr std::string_view reserved[] = {"host",    "content-length", "transfer-encoding",
                                             "connection", "upgrade",     "te",
                                             "trailer", "keep-alive",     "proxy-connection"};
    for (const std::string_view r : reserved) {
        if (equals_ignore_case(name, r)) {
            return true;
        }
    }
    return false;
}

const wchar_t* method_verb(HttpMethod m) noexcept
{
    switch (m) {
    case HttpMethod::GET:
        return L"GET";
    case HttpMethod::POST:
        return L"POST";
    case HttpMethod::PUT:
        return L"PUT";
    case HttpMethod::DELETE_:
        return L"DELETE";
    }
    return nullptr;
}

// Everything the WinHTTP callback touches. Owned jointly by send() and by a
// heap shared_ptr registered as the request handle's context, which the
// HANDLE_CLOSING notification frees. The callback never touches the
// transport itself, so a late callback outlives nothing it needs.
struct RequestContext {
    RequestSlot slot;
    std::string body;  // Must stay alive until the send completes.
    std::uint16_t status{0};
    std::vector<HttpHeader> headers;
    std::string response_body;
    std::vector<char> read_buffer;

    RequestContext() = default;
    RequestContext(const RequestContext&) = delete;
    RequestContext& operator=(const RequestContext&) = delete;

    // A request body or a discarded late response may carry a credential or
    // a session token.
    ~RequestContext()
    {
        secure_wipe(body);
        secure_wipe(response_body);
        volatile char* p = read_buffer.data();
        for (std::size_t i = 0; i < read_buffer.size(); ++i) {
            p[i] = 0;
        }
    }
};

using ContextHolder = std::shared_ptr<RequestContext>;

std::string narrow_ascii(std::wstring_view w)
{
    std::string out;
    out.reserve(w.size());
    for (const wchar_t c : w) {
        out.push_back((c >= 0x20 && c <= 0x7E) || c == L'\t' ? static_cast<char>(c) : '?');
    }
    return out;
}

bool read_status_and_headers(HINTERNET request, RequestContext& ctx) noexcept
{
    try {
        DWORD code = 0;
        DWORD size = sizeof(code);
        if (!WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                 WINHTTP_HEADER_NAME_BY_INDEX, &code, &size,
                                 WINHTTP_NO_HEADER_INDEX) ||
            code > 999) {
            return false;
        }
        ctx.status = static_cast<std::uint16_t>(code);

        DWORD bytes = 0;
        WinHttpQueryHeaders(request, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX,
                            WINHTTP_NO_OUTPUT_BUFFER, &bytes, WINHTTP_NO_HEADER_INDEX);
        if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || bytes == 0) {
            return false;
        }
        std::wstring raw(bytes / sizeof(wchar_t), L'\0');
        if (!WinHttpQueryHeaders(request, WINHTTP_QUERY_RAW_HEADERS_CRLF,
                                 WINHTTP_HEADER_NAME_BY_INDEX, raw.data(), &bytes,
                                 WINHTTP_NO_HEADER_INDEX)) {
            return false;
        }
        raw.resize(bytes / sizeof(wchar_t));
        const std::string text = narrow_ascii(raw);
        std::size_t pos = text.find("\r\n");  // Skip the status line.
        while (pos != std::string::npos) {
            pos += 2;
            const std::size_t end = text.find("\r\n", pos);
            const std::string_view line =
                std::string_view{text}.substr(pos, end == std::string::npos ? std::string::npos
                                                                            : end - pos);
            const std::size_t colon = line.find(':');
            if (!line.empty() && colon != std::string_view::npos) {
                std::string_view value = line.substr(colon + 1);
                while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) {
                    value.remove_prefix(1);
                }
                ctx.headers.push_back(HttpHeader{std::string{line.substr(0, colon)}, std::string{value}});
            }
            pos = end;
        }
        return true;
    } catch (...) {
        return false;
    }
}

void request_more(HINTERNET request, RequestContext& ctx) noexcept
{
    if (!WinHttpQueryDataAvailable(request, nullptr)) {
        ctx.slot.fail(GetLastError());
    }
}

void CALLBACK on_status(HINTERNET handle, DWORD_PTR context, DWORD status, LPVOID info,
                        DWORD info_length)
{
    if (context == 0) {
        return;  // Session or connection handle.
    }
    auto* holder = reinterpret_cast<ContextHolder*>(context);
    if (status == WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING) {
        delete holder;
        return;
    }
    RequestContext& ctx = **holder;
    if (ctx.slot.state() != RequestSlot::State::PENDING) {
        return;  // Resolved or fenced: anything late is discarded.
    }
    try {
        switch (status) {
        case WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE:
            if (!WinHttpReceiveResponse(handle, nullptr)) {
                ctx.slot.fail(GetLastError());
            }
            break;
        case WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE:
            if (!read_status_and_headers(handle, ctx)) {
                ctx.slot.fail(GetLastError());
                break;
            }
            request_more(handle, ctx);
            break;
        case WINHTTP_CALLBACK_STATUS_DATA_AVAILABLE: {
            const DWORD available = info != nullptr ? *static_cast<const DWORD*>(info) : 0;
            if (available == 0) {
                ctx.slot.deliver(HttpResponse{ctx.status, std::move(ctx.headers),
                                              std::move(ctx.response_body)});
                break;
            }
            if (ctx.response_body.size() + available > max_response_body_bytes) {
                ctx.slot.fail(error_response_too_large);
                break;
            }
            const DWORD chunk = available < read_chunk_bytes ? available : read_chunk_bytes;
            ctx.read_buffer.resize(chunk);
            if (!WinHttpReadData(handle, ctx.read_buffer.data(), chunk, nullptr)) {
                ctx.slot.fail(GetLastError());
            }
            break;
        }
        case WINHTTP_CALLBACK_STATUS_READ_COMPLETE:
            if (info_length == 0) {
                ctx.slot.deliver(HttpResponse{ctx.status, std::move(ctx.headers),
                                              std::move(ctx.response_body)});
                break;
            }
            if (ctx.response_body.size() + info_length > max_response_body_bytes) {
                ctx.slot.fail(error_response_too_large);
                break;
            }
            ctx.response_body.append(static_cast<const char*>(info), info_length);
            request_more(handle, ctx);
            break;
        case WINHTTP_CALLBACK_STATUS_REQUEST_ERROR: {
            const auto* result = static_cast<const WINHTTP_ASYNC_RESULT*>(info);
            ctx.slot.fail(result != nullptr ? result->dwError : ERROR_WINHTTP_INTERNAL_ERROR);
            break;
        }
        case WINHTTP_CALLBACK_STATUS_SECURE_FAILURE:
            // Certificate, host name, or revocation failure: never ignored.
            ctx.slot.fail(ERROR_WINHTTP_SECURE_FAILURE);
            break;
        default:
            break;
        }
    } catch (...) {
        ctx.slot.fail(ERROR_NOT_ENOUGH_MEMORY);
    }
}

}  // namespace

// ---------------------------------------------------------------------------
// detail
// ---------------------------------------------------------------------------

namespace detail {

std::wstring widen_ascii(std::string_view s)
{
    std::wstring out;
    out.reserve(s.size());
    for (const char c : s) {
        out.push_back(static_cast<wchar_t>(static_cast<unsigned char>(c)));
    }
    return out;
}

void* open_session(const std::optional<ProxySetting>& proxy, bool async,
                   const SessionTimeouts& timeouts, std::uint32_t& os_error) noexcept
{
    try {
        DWORD access = WINHTTP_ACCESS_TYPE_NO_PROXY;
        std::wstring proxy_name;
        if (proxy) {
            access = WINHTTP_ACCESS_TYPE_NAMED_PROXY;
            proxy_name = widen_ascii(proxy->host + ":" + std::to_string(proxy->port));
        }
        HINTERNET session =
            WinHttpOpen(L"live-transport", access,
                        proxy ? proxy_name.c_str() : WINHTTP_NO_PROXY_NAME,
                        WINHTTP_NO_PROXY_BYPASS, async ? WINHTTP_FLAG_ASYNC : 0);
        if (session == nullptr) {
            os_error = GetLastError();
            return nullptr;
        }
        DWORD protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 | WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3;
        if (!WinHttpSetOption(session, WINHTTP_OPTION_SECURE_PROTOCOLS, &protocols,
                              sizeof(protocols)) ||
            !WinHttpSetTimeouts(session, static_cast<int>(timeouts.resolve.count()),
                                static_cast<int>(timeouts.connect.count()),
                                static_cast<int>(timeouts.send.count()),
                                static_cast<int>(timeouts.receive.count()))) {
            os_error = GetLastError();
            WinHttpCloseHandle(session);
            return nullptr;
        }
        return session;
    } catch (...) {
        os_error = ERROR_NOT_ENOUGH_MEMORY;
        return nullptr;
    }
}

bool apply_request_policy(void* request, std::uint32_t& os_error) noexcept
{
    HINTERNET h = as_handle(request);
    DWORD redirect = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
    DWORD disable = WINHTTP_DISABLE_COOKIES | WINHTTP_DISABLE_REDIRECTS | WINHTTP_DISABLE_AUTHENTICATION;
    DWORD autologon = WINHTTP_AUTOLOGON_SECURITY_LEVEL_HIGH;
    DWORD enable = WINHTTP_ENABLE_SSL_REVOCATION;
    const bool ok =
        WinHttpSetOption(h, WINHTTP_OPTION_REDIRECT_POLICY, &redirect, sizeof(redirect)) &&
        WinHttpSetOption(h, WINHTTP_OPTION_DISABLE_FEATURE, &disable, sizeof(disable)) &&
        WinHttpSetOption(h, WINHTTP_OPTION_AUTOLOGON_POLICY, &autologon, sizeof(autologon)) &&
        WinHttpSetOption(h, WINHTTP_OPTION_ENABLE_FEATURE, &enable, sizeof(enable));
    if (!ok) {
        os_error = GetLastError();
    }
    return ok;
}

void close_handle(void* handle) noexcept
{
    if (handle != nullptr) {
        WinHttpCloseHandle(as_handle(handle));
    }
}

}  // namespace detail

// ---------------------------------------------------------------------------
// Pre-network checks
// ---------------------------------------------------------------------------

std::string_view to_string(RefusalReason v) noexcept
{
    switch (v) {
    case RefusalReason::WINDOW_CLOSED:
        return "WINDOW_CLOSED";
    case RefusalReason::INVALID_TARGET:
        return "INVALID_TARGET";
    case RefusalReason::ORIGIN_MISMATCH:
        return "ORIGIN_MISMATCH";
    case RefusalReason::INVALID_METHOD:
        return "INVALID_METHOD";
    case RefusalReason::INVALID_OPERATION:
        return "INVALID_OPERATION";
    case RefusalReason::INVALID_HEADER:
        return "INVALID_HEADER";
    case RefusalReason::BODY_TOO_LARGE:
        return "BODY_TOO_LARGE";
    case RefusalReason::SETUP_FAILED:
        return "SETUP_FAILED";
    }
    return "INVALID";
}

std::optional<RefusalReason> check_request(const HttpRequest& request, const Endpoint& base) noexcept
{
    if (request.operation.empty()) {
        return RefusalReason::INVALID_OPERATION;
    }
    if (static_cast<std::uint8_t>(request.method) >= http_method_count) {
        return RefusalReason::INVALID_METHOD;
    }
    const EndpointResult target = parse_endpoint(request.target, Scheme::HTTPS);
    const auto* endpoint = std::get_if<Endpoint>(&target);
    if (endpoint == nullptr) {
        return RefusalReason::INVALID_TARGET;
    }
    if (!same_origin(*endpoint, base) ||
        !endpoint->path_and_query.starts_with(base.path_and_query)) {
        return RefusalReason::ORIGIN_MISMATCH;
    }
    for (const HttpHeader& h : request.headers) {
        if (!is_header_token(h.name) || reserved_header(h.name) || !header_value_ok(h.value)) {
            return RefusalReason::INVALID_HEADER;
        }
    }
    if (request.body.size() > max_request_body_bytes) {
        return RefusalReason::BODY_TOO_LARGE;
    }
    return std::nullopt;
}

// ---------------------------------------------------------------------------
// RequestSlot
// ---------------------------------------------------------------------------

bool RequestSlot::deliver(HttpResponse response) noexcept
{
    {
        std::lock_guard lock{mutex_};
        if (state_ != State::PENDING) {
            return false;
        }
        response_ = std::move(response);
        state_ = State::RESPONDED;
    }
    resolved_.notify_all();
    return true;
}

bool RequestSlot::fail(std::uint32_t os_error) noexcept
{
    {
        std::lock_guard lock{mutex_};
        if (state_ != State::PENDING) {
            return false;
        }
        os_error_ = os_error;
        state_ = State::FAILED;
    }
    resolved_.notify_all();
    return true;
}

bool RequestSlot::fence() noexcept
{
    {
        std::lock_guard lock{mutex_};
        if (state_ != State::PENDING) {
            return false;
        }
        state_ = State::FENCED;
    }
    resolved_.notify_all();
    return true;
}

RequestSlot::State RequestSlot::wait_until(std::chrono::steady_clock::time_point deadline) noexcept
{
    std::unique_lock lock{mutex_};
    resolved_.wait_until(lock, deadline, [this] { return state_ != State::PENDING; });
    if (state_ == State::PENDING) {
        state_ = State::FENCED;
    }
    return state_;
}

RequestSlot::State RequestSlot::state() const noexcept
{
    std::lock_guard lock{mutex_};
    return state_;
}

std::uint32_t RequestSlot::os_error() const noexcept
{
    std::lock_guard lock{mutex_};
    return os_error_;
}

std::optional<HttpResponse> RequestSlot::take_response() noexcept
{
    std::lock_guard lock{mutex_};
    if (state_ != State::RESPONDED || !response_) {
        return std::nullopt;
    }
    std::optional<HttpResponse> out = std::move(response_);
    response_.reset();
    return out;
}

// ---------------------------------------------------------------------------
// WinHttpRestTransport
// ---------------------------------------------------------------------------

struct WinHttpRestTransport::Impl {
    RestConfig config;
    TelemetrySink* sink{nullptr};
    void* session{nullptr};
    void* connection{nullptr};
    std::atomic<bool> closed{false};
    std::mutex in_flight_mutex;
    std::weak_ptr<RequestContext> in_flight;
    std::uint64_t sequence{0};

    ~Impl()
    {
        detail::close_handle(connection);
        detail::close_handle(session);
    }

    void report(TelemetryRecord& record, std::chrono::steady_clock::time_point start) noexcept
    {
        if (sink == nullptr) {
            return;
        }
        record.duration(std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start));
        sink->record(record);
    }
};

WinHttpRestTransport::WinHttpRestTransport(std::unique_ptr<Impl> impl) noexcept
    : impl_{std::move(impl)}
{}

WinHttpRestTransport::~WinHttpRestTransport()
{
    shutdown();
}

WinHttpRestTransport::CreateResult WinHttpRestTransport::create(const RestConfig& config,
                                                                TelemetrySink* sink) noexcept
{
    try {
        if (!limits_valid(config.limits) || config.base.scheme != Scheme::HTTPS) {
            return StartupError{StartupErrorKind::INVALID_CONFIGURATION, 0};
        }
        auto impl = std::make_unique<Impl>();
        impl->config = config;
        impl->sink = sink;

        std::uint32_t error = 0;
        const detail::SessionTimeouts timeouts{config.limits.resolve, config.limits.connect,
                                               config.limits.tls_handshake, config.limits.receive};
        impl->session = detail::open_session(config.proxy, true, timeouts, error);
        if (impl->session == nullptr) {
            return StartupError{StartupErrorKind::SESSION_FAILED, error};
        }
        if (WinHttpSetStatusCallback(as_handle(impl->session), &on_status,
                                     WINHTTP_CALLBACK_FLAG_ALL_NOTIFICATIONS,
                                     0) == WINHTTP_INVALID_STATUS_CALLBACK) {
            return StartupError{StartupErrorKind::OPTION_FAILED, GetLastError()};
        }
        // WinHttpConnect records the target only; it opens no connection.
        const std::wstring host = detail::widen_ascii(config.base.host);
        impl->connection = WinHttpConnect(as_handle(impl->session), host.c_str(),
                                          static_cast<INTERNET_PORT>(config.base.port), 0);
        if (impl->connection == nullptr) {
            return StartupError{StartupErrorKind::SESSION_FAILED, GetLastError()};
        }
        return std::unique_ptr<WinHttpRestTransport>{new WinHttpRestTransport{std::move(impl)}};
    } catch (...) {
        return StartupError{StartupErrorKind::OUT_OF_MEMORY, 0};
    }
}

void WinHttpRestTransport::shutdown() noexcept
{
    impl_->closed = true;
    std::shared_ptr<RequestContext> ctx;
    {
        std::lock_guard lock{impl_->in_flight_mutex};
        ctx = impl_->in_flight.lock();
    }
    if (ctx) {
        ctx->slot.fence();
    }
}

HttpResult WinHttpRestTransport::send(const HttpRequest& request) noexcept
{
    const auto start = std::chrono::steady_clock::now();
    const auto deadline = start + impl_->config.limits.send_window;
    TelemetryRecord record;
    record.operation(request.operation).method(request.method).connection(++impl_->sequence);
    for (const HttpHeader& h : request.headers) {
        record.header(h.name);
    }

    auto refuse = [&](RefusalReason reason, std::uint32_t os_error) noexcept {
        try {
            std::string kind{to_string(TransportFailure::NOT_SENT)};
            kind += '_';
            kind += to_string(reason);
            record.failure(kind);
        } catch (...) {
            record.failure(to_string(TransportFailure::NOT_SENT));
        }
        if (os_error != 0) {
            record.os_error(os_error);
        }
        impl_->report(record, start);
        return HttpResult{TransportFailure::NOT_SENT};
    };

    if (impl_->closed) {
        return refuse(RefusalReason::WINDOW_CLOSED, 0);
    }
    if (const std::optional<RefusalReason> reason = check_request(request, impl_->config.base)) {
        return refuse(*reason, 0);
    }

    HINTERNET handle = nullptr;
    std::shared_ptr<RequestContext> ctx;
    try {
        EndpointResult parsed = parse_endpoint(request.target, Scheme::HTTPS);
        std::wstring path = detail::widen_ascii(std::get<Endpoint>(parsed).path_and_query);
        secure_wipe(std::get<Endpoint>(parsed).path_and_query);

        ctx = std::make_shared<RequestContext>();
        ctx->body = request.body;

        handle = WinHttpOpenRequest(as_handle(impl_->connection), method_verb(request.method),
                                    path.c_str(), nullptr, WINHTTP_NO_REFERER,
                                    WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
        secure_wipe(path);
        if (handle == nullptr) {
            return refuse(RefusalReason::SETUP_FAILED, GetLastError());
        }

        auto* holder = new ContextHolder{ctx};
        if (!WinHttpSetOption(handle, WINHTTP_OPTION_CONTEXT_VALUE, &holder, sizeof(holder))) {
            const DWORD error = GetLastError();
            delete holder;
            WinHttpCloseHandle(handle);
            return refuse(RefusalReason::SETUP_FAILED, error);
        }
        // From here, closing the handle frees `holder` (HANDLE_CLOSING).

        std::uint32_t error = 0;
        const RestLimits& l = impl_->config.limits;
        if (!detail::apply_request_policy(handle, error) ||
            !WinHttpSetTimeouts(handle, static_cast<int>(to_dword_ms(l.resolve)),
                                static_cast<int>(to_dword_ms(l.connect)),
                                static_cast<int>(to_dword_ms(l.tls_handshake)),
                                static_cast<int>(to_dword_ms(l.receive)))) {
            if (error == 0) {
                error = GetLastError();
            }
            WinHttpCloseHandle(handle);
            return refuse(RefusalReason::SETUP_FAILED, error);
        }

        if (!request.headers.empty()) {
            std::wstring headers;
            for (const HttpHeader& h : request.headers) {
                headers += detail::widen_ascii(h.name);
                headers += L": ";
                headers += detail::widen_ascii(h.value);
                headers += L"\r\n";
            }
            const BOOL added = WinHttpAddRequestHeaders(handle, headers.c_str(), static_cast<DWORD>(-1L),
                                                        WINHTTP_ADDREQ_FLAG_ADD);
            const DWORD add_error = GetLastError();
            secure_wipe(headers);
            if (!added) {
                WinHttpCloseHandle(handle);
                return refuse(RefusalReason::SETUP_FAILED, add_error);
            }
        }
    } catch (...) {
        if (handle != nullptr) {
            WinHttpCloseHandle(handle);
        }
        return refuse(RefusalReason::SETUP_FAILED, ERROR_NOT_ENOUGH_MEMORY);
    }

    // Hand-off. From the WinHttpSendRequest call on, the request may have
    // left the process: every failure is OUTCOME_UNKNOWN.
    {
        std::lock_guard lock{impl_->in_flight_mutex};
        impl_->in_flight = ctx;
    }
    if (impl_->closed) {
        ctx->slot.fence();
    } else {
        const auto length = static_cast<DWORD>(ctx->body.size());
        void* data = length == 0 ? WINHTTP_NO_REQUEST_DATA : static_cast<void*>(ctx->body.data());
        if (!WinHttpSendRequest(handle, WINHTTP_NO_ADDITIONAL_HEADERS, 0, data, length, length, 0)) {
            ctx->slot.fail(GetLastError());
        }
    }
    const RequestSlot::State state = ctx->slot.wait_until(deadline);
    // Closing the handle is the fence: WinHTTP stops the request, and any
    // notification still in flight finds the slot resolved and is discarded.
    WinHttpCloseHandle(handle);
    {
        std::lock_guard lock{impl_->in_flight_mutex};
        impl_->in_flight.reset();
    }

    if (state == RequestSlot::State::RESPONDED) {
        std::optional<HttpResponse> response = ctx->slot.take_response();
        if (response) {
            record.status(response->status).bytes_received(response->body.size());
            record.bytes_sent(ctx->body.size());
            impl_->report(record, start);
            return HttpResult{std::move(*response)};
        }
    }
    record.failure(to_string(TransportFailure::OUTCOME_UNKNOWN));
    if (ctx->slot.os_error() != 0) {
        record.os_error(ctx->slot.os_error());
    }
    impl_->report(record, start);
    return HttpResult{TransportFailure::OUTCOME_UNKNOWN};
}

}  // namespace live_transport
