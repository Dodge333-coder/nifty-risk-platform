#include <live_transport/win_websocket_io_transport.hpp>

#include <live_transport/win_http_rest_transport.hpp>

#include <windows.h>
#include <winhttp.h>

#include <atomic>

namespace live_transport {

using trading_platform::adapters::SocketIoFrame;
using trading_platform::adapters::SocketIoFrameKind;
using trading_platform::adapters::SocketIoOpenStatus;
using trading_platform::adapters::SocketIoParameter;
using trading_platform::adapters::SocketIoSubscription;

namespace {

// ---------------------------------------------------------------------------
// Minimal JSON scanning for the Socket.IO event array. The transport only
// splits the array into the event name and the raw text of its first
// argument; the payload is parsed by the core's translation layer.
// ---------------------------------------------------------------------------

constexpr int max_json_depth = 64;

void skip_ws(std::string_view s, std::size_t& i) noexcept
{
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r')) {
        ++i;
    }
}

// Skips a JSON string starting at s[i] == '"'. False if unterminated.
bool skip_string(std::string_view s, std::size_t& i) noexcept
{
    ++i;
    while (i < s.size()) {
        const char c = s[i];
        if (c == '\\') {
            i += 2;
            continue;
        }
        ++i;
        if (c == '"') {
            return true;
        }
    }
    return false;
}

// Skips one JSON value. False if it is malformed or too deep.
bool skip_value(std::string_view s, std::size_t& i) noexcept
{
    skip_ws(s, i);
    if (i >= s.size()) {
        return false;
    }
    const char c = s[i];
    if (c == '"') {
        return skip_string(s, i);
    }
    if (c == '{' || c == '[') {
        char stack[max_json_depth];
        int depth = 0;
        while (i < s.size()) {
            const char d = s[i];
            if (d == '"') {
                if (!skip_string(s, i)) {
                    return false;
                }
                continue;
            }
            if (d == '{' || d == '[') {
                if (depth == max_json_depth) {
                    return false;
                }
                stack[depth++] = d == '{' ? '}' : ']';
            } else if (d == '}' || d == ']') {
                if (depth == 0 || stack[depth - 1] != d) {
                    return false;
                }
                --depth;
                if (depth == 0) {
                    ++i;
                    return true;
                }
            }
            ++i;
        }
        return false;
    }
    const std::size_t start = i;
    while (i < s.size()) {
        const char d = s[i];
        const bool literal = (d >= 'a' && d <= 'z') || (d >= '0' && d <= '9') || d == '-' ||
                             d == '+' || d == '.' || d == 'E';
        if (!literal) {
            break;
        }
        ++i;
    }
    return i > start;
}

// Decodes the JSON string at s[i] == '"'. Only escapes that decode to ASCII
// are accepted.
std::optional<std::string> read_string(std::string_view s, std::size_t& i)
{
    if (i >= s.size() || s[i] != '"') {
        return std::nullopt;
    }
    ++i;
    std::string out;
    while (i < s.size()) {
        const char c = s[i++];
        if (c == '"') {
            return out;
        }
        if (c != '\\') {
            out.push_back(c);
            continue;
        }
        if (i >= s.size()) {
            return std::nullopt;
        }
        const char e = s[i++];
        switch (e) {
        case '"':
        case '\\':
        case '/':
            out.push_back(e);
            break;
        case 'b':
            out.push_back('\b');
            break;
        case 'f':
            out.push_back('\f');
            break;
        case 'n':
            out.push_back('\n');
            break;
        case 'r':
            out.push_back('\r');
            break;
        case 't':
            out.push_back('\t');
            break;
        case 'u': {
            if (i + 4 > s.size()) {
                return std::nullopt;
            }
            unsigned value = 0;
            for (int k = 0; k < 4; ++k) {
                const char h = s[i++];
                value <<= 4;
                if (h >= '0' && h <= '9') {
                    value |= static_cast<unsigned>(h - '0');
                } else if (h >= 'a' && h <= 'f') {
                    value |= static_cast<unsigned>(h - 'a' + 10);
                } else if (h >= 'A' && h <= 'F') {
                    value |= static_cast<unsigned>(h - 'A' + 10);
                } else {
                    return std::nullopt;
                }
            }
            if (value >= 0x80) {
                return std::nullopt;
            }
            out.push_back(static_cast<char>(value));
            break;
        }
        default:
            return std::nullopt;
        }
    }
    return std::nullopt;
}

struct EventArray {
    std::string name;
    std::string payload;  // Raw JSON text of the first argument; empty if none.
};

// Most decimal digits of an event name written as a JSON integer.
constexpr std::size_t max_numeric_event_name_digits = 10;

// A JSON integer without sign, fraction, exponent, or leading zero, at most
// max_numeric_event_name_digits digits, as its decimal text.
std::optional<std::string> read_numeric_name(std::string_view s, std::size_t& i)
{
    const std::size_t start = i;
    while (i < s.size() && s[i] >= '0' && s[i] <= '9') {
        ++i;
    }
    const std::size_t digits = i - start;
    if (digits == 0 || digits > max_numeric_event_name_digits || (digits > 1 && s[start] == '0')) {
        return std::nullopt;
    }
    if (i < s.size() && (s[i] == '.' || s[i] == 'e' || s[i] == 'E')) {
        return std::nullopt;
    }
    return std::string{s.substr(start, digits)};
}

// `numeric_names`: an event name may also be a JSON integer (LIVE-TR-008).
std::optional<EventArray> parse_event_array(std::string_view s, bool numeric_names)
{
    std::size_t i = 0;
    skip_ws(s, i);
    if (i >= s.size() || s[i] != '[') {
        return std::nullopt;
    }
    ++i;
    skip_ws(s, i);
    std::optional<std::string> name;
    if (numeric_names && i < s.size() && s[i] >= '0' && s[i] <= '9') {
        name = read_numeric_name(s, i);
    } else {
        name = read_string(s, i);
    }
    if (!name || name->empty()) {
        return std::nullopt;
    }
    EventArray out{std::move(*name), {}};
    bool first_argument = true;
    for (;;) {
        skip_ws(s, i);
        if (i >= s.size()) {
            return std::nullopt;
        }
        if (s[i] == ']') {
            ++i;
            break;
        }
        if (s[i] != ',') {
            return std::nullopt;
        }
        ++i;
        skip_ws(s, i);
        const std::size_t start = i;
        if (!skip_value(s, i)) {
            return std::nullopt;
        }
        if (first_argument) {
            out.payload.assign(s.substr(start, i - start));
            first_argument = false;
        }
    }
    skip_ws(s, i);
    if (i != s.size()) {
        return std::nullopt;
    }
    return out;
}

bool printable_ascii(std::string_view s) noexcept
{
    for (const char c : s) {
        if (c < ' ' || c > '~') {
            return false;
        }
    }
    return true;
}

bool valid_namespace(std::string_view ns) noexcept
{
    if (ns.empty() || ns.front() != '/' || ns.size() > 128) {
        return false;
    }
    for (const char c : ns) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                        c == '_' || c == '-' || c == '/';
        if (!ok) {
            return false;
        }
    }
    return true;
}

// ---------------------------------------------------------------------------
// WinHTTP WebSocket link and connector
// ---------------------------------------------------------------------------

HINTERNET as_handle(void* h) noexcept
{
    return static_cast<HINTERNET>(h);
}

class WinHttpLink final : public detail::StreamLink {
  public:
    explicit WinHttpLink(HINTERNET socket) noexcept : socket_{socket} {}

    ~WinHttpLink() override
    {
        abort();
        volatile char* p = buffer_.data();
        for (std::size_t i = 0; i < buffer_.size(); ++i) {
            p[i] = 0;
        }
    }

    WinHttpLink(const WinHttpLink&) = delete;
    WinHttpLink& operator=(const WinHttpLink&) = delete;

    // Serialized: the supervisor thread (protocol replies) and the watchdog
    // thread (Engine.IO v3 client pings) may both send.
    bool send_text(std::string_view text) noexcept override
    {
        std::lock_guard send_lock{send_mutex_};
        HINTERNET socket = current();
        if (socket == nullptr || text.size() > max_stream_message_bytes) {
            return false;
        }
        const DWORD result = WinHttpWebSocketSend(
            socket, WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE,
            const_cast<char*>(text.data()), static_cast<DWORD>(text.size()));
        if (result != NO_ERROR) {
            last_error_ = result;
            return false;
        }
        return true;
    }

    detail::LinkReceiveStatus receive(std::string& message,
                                      detail::LinkMessageKind& kind) noexcept override
    {
        message.clear();
        try {
            buffer_.resize(read_chunk_bytes);
        } catch (...) {
            last_error_ = ERROR_NOT_ENOUGH_MEMORY;
            return detail::LinkReceiveStatus::FAILED;
        }
        for (;;) {
            HINTERNET socket = current();
            if (socket == nullptr) {
                return detail::LinkReceiveStatus::FAILED;
            }
            DWORD read = 0;
            WINHTTP_WEB_SOCKET_BUFFER_TYPE type{};
            const DWORD result = WinHttpWebSocketReceive(socket, buffer_.data(),
                                                         static_cast<DWORD>(buffer_.size()), &read,
                                                         &type);
            if (result != NO_ERROR) {
                last_error_ = result;
                return detail::LinkReceiveStatus::FAILED;
            }
            if (type == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE) {
                return detail::LinkReceiveStatus::CLOSED;
            }
            if (message.size() + read > max_stream_message_bytes) {
                return detail::LinkReceiveStatus::TOO_LARGE;
            }
            try {
                message.append(buffer_.data(), read);
            } catch (...) {
                last_error_ = ERROR_NOT_ENOUGH_MEMORY;
                return detail::LinkReceiveStatus::FAILED;
            }
            switch (type) {
            case WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE:
                kind = detail::LinkMessageKind::TEXT;
                return detail::LinkReceiveStatus::MESSAGE;
            case WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE:
                kind = detail::LinkMessageKind::BINARY;
                return detail::LinkReceiveStatus::MESSAGE;
            case WINHTTP_WEB_SOCKET_UTF8_FRAGMENT_BUFFER_TYPE:
            case WINHTTP_WEB_SOCKET_BINARY_FRAGMENT_BUFFER_TYPE:
                continue;
            default:
                return detail::LinkReceiveStatus::FAILED;
            }
        }
    }

    // Closing the handle is WinHTTP's way to cancel a blocked call on it.
    void abort() noexcept override
    {
        HINTERNET socket = nullptr;
        {
            std::lock_guard lock{mutex_};
            socket = socket_;
            socket_ = nullptr;
        }
        if (socket != nullptr) {
            WinHttpCloseHandle(socket);
        }
    }

    std::uint32_t last_error() const noexcept override { return last_error_; }

  private:
    static constexpr std::size_t read_chunk_bytes = 64U * 1024U;

    HINTERNET current() noexcept
    {
        std::lock_guard lock{mutex_};
        return socket_;
    }

    std::mutex mutex_;
    std::mutex send_mutex_;
    HINTERNET socket_;
    std::vector<char> buffer_;
    std::atomic<std::uint32_t> last_error_{0};
};

class WinHttpStreamConnector final : public detail::StreamConnector {
  public:
    WinHttpStreamConnector(const StreamConfig& config, void* session) noexcept
        : config_{config}, session_{session}
    {}

    ~WinHttpStreamConnector() override { detail::close_handle(session_); }

    WinHttpStreamConnector(const WinHttpStreamConnector&) = delete;
    WinHttpStreamConnector& operator=(const WinHttpStreamConnector&) = delete;

    std::unique_ptr<detail::StreamLink> connect(std::string_view path_and_query,
                                                std::uint32_t& os_error) noexcept override
    {
        HINTERNET connection = nullptr;
        HINTERNET request = nullptr;
        bool published = false;
        // The request handle is closed exactly once: by cancel() if it took
        // the handle, otherwise here.
        auto release_request = [&]() noexcept {
            const bool owned = published ? unpublish(request) : true;
            published = false;
            if (owned && request != nullptr) {
                WinHttpCloseHandle(request);
            }
            request = nullptr;
            return owned;
        };
        auto fail = [&](DWORD error) -> std::unique_ptr<detail::StreamLink> {
            os_error = error;
            release_request();
            if (connection != nullptr) {
                WinHttpCloseHandle(connection);
            }
            return nullptr;
        };
        try {
            const std::wstring host = detail::widen_ascii(config_.uri.host);
            connection = WinHttpConnect(as_handle(session_), host.c_str(),
                                        static_cast<INTERNET_PORT>(config_.uri.port), 0);
            if (connection == nullptr) {
                return fail(GetLastError());
            }
            std::wstring path = detail::widen_ascii(path_and_query);
            request = WinHttpOpenRequest(connection, L"GET", path.c_str(), nullptr,
                                         WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                         WINHTTP_FLAG_SECURE);
            secure_wipe(path);
            if (request == nullptr) {
                return fail(GetLastError());
            }
            std::uint32_t policy_error = 0;
            if (!detail::apply_request_policy(request, policy_error)) {
                return fail(policy_error);
            }
            if (!WinHttpSetOption(request, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, nullptr, 0)) {
                return fail(GetLastError());
            }
            if (!publish(request)) {
                return fail(ERROR_CANCELLED);
            }
            published = true;
            if (!WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                    WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
                !WinHttpReceiveResponse(request, nullptr)) {
                return fail(GetLastError());
            }
            DWORD status = 0;
            DWORD size = sizeof(status);
            if (!WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                     WINHTTP_HEADER_NAME_BY_INDEX, &status, &size,
                                     WINHTTP_NO_HEADER_INDEX) ||
                status != HTTP_STATUS_SWITCH_PROTOCOLS) {
                return fail(ERROR_WINHTTP_INVALID_SERVER_RESPONSE);
            }
            HINTERNET socket = WinHttpWebSocketCompleteUpgrade(request, 0);
            if (socket == nullptr) {
                return fail(GetLastError());
            }
            auto link = std::make_unique<WinHttpLink>(socket);  // Owns the socket now.
            const bool owned = release_request();
            WinHttpCloseHandle(connection);
            connection = nullptr;
            bool cancelled = !owned;
            {
                std::lock_guard lock{mutex_};
                cancelled = cancelled || cancelled_;
            }
            if (cancelled) {
                os_error = ERROR_CANCELLED;
                return nullptr;  // The link's destructor closes the socket.
            }
            return link;
        } catch (...) {
            return fail(ERROR_NOT_ENOUGH_MEMORY);
        }
    }

    void cancel() noexcept override
    {
        HINTERNET request = nullptr;
        {
            std::lock_guard lock{mutex_};
            cancelled_ = true;
            request = in_progress_;
            in_progress_ = nullptr;
        }
        if (request != nullptr) {
            // Unblocks the send or receive in progress. connect() sees that it
            // no longer owns the handle and does not close it again.
            WinHttpCloseHandle(request);
        }
    }

    void rearm() noexcept override
    {
        std::lock_guard lock{mutex_};
        cancelled_ = false;
    }

  private:
    bool publish(HINTERNET request) noexcept
    {
        std::lock_guard lock{mutex_};
        if (cancelled_) {
            return false;
        }
        in_progress_ = request;
        return true;
    }

    // True if `request` was still published (cancel() did not take it).
    bool unpublish(HINTERNET request) noexcept
    {
        std::lock_guard lock{mutex_};
        const bool owned = in_progress_ == request;
        if (owned) {
            in_progress_ = nullptr;
        }
        return owned;
    }

    StreamConfig config_;
    void* session_;
    std::mutex mutex_;
    bool cancelled_{false};
    HINTERNET in_progress_{nullptr};
};

}  // namespace

namespace detail {

std::unique_ptr<StreamConnector> make_winhttp_stream_connector(const StreamConfig& config,
                                                               std::uint32_t& os_error) noexcept
{
    try {
        // WinHTTP has no separate TLS handshake timeout; the handshake runs in
        // its send phase. The receive timeout bounds the upgrade response and
        // every WebSocket receive by the keep-alive window.
        const SessionTimeouts timeouts{config.limits.resolve, config.limits.connect,
                                       config.limits.tls_handshake, config.limits.keepalive_window};
        void* session = open_session(config.proxy, false, timeouts, os_error);
        if (session == nullptr) {
            return nullptr;
        }
        return std::make_unique<WinHttpStreamConnector>(config, session);
    } catch (...) {
        os_error = ERROR_NOT_ENOUGH_MEMORY;
        return nullptr;
    }
}

}  // namespace detail

// ---------------------------------------------------------------------------
// SocketIoProtocol
// ---------------------------------------------------------------------------

bool SocketIoProtocol::validate(const SocketIoSubscription& subscription) noexcept
{
    if (!valid_namespace(subscription.namespace_name) || subscription.events.empty() ||
        subscription.events.size() > 256) {
        return false;
    }
    for (const std::string& event : subscription.events) {
        if (event.empty() || event.size() > 128 || !printable_ascii(event) ||
            event.find_first_of("\"\\") != std::string::npos) {
            return false;
        }
    }
    for (const SocketIoParameter& p : subscription.parameters) {
        if (!is_protocol_identifier(p.name) || p.value.size() > Credential::max_size ||
            !printable_ascii(p.value)) {
            return false;
        }
    }
    return true;
}

bool SocketIoProtocol::configure(const SocketIoSubscription& subscription) noexcept
{
    if (!validate(subscription)) {
        return false;
    }
    try {
        namespace_ = subscription.namespace_name;
        events_ = subscription.events;
    } catch (...) {
        return false;
    }
    reset();
    return true;
}

void SocketIoProtocol::reset() noexcept
{
    state_ = State::AWAIT_OPEN;
    attachments_left_ = 0;
    pending_wanted_ = false;
    pending_.event_name.clear();
    pending_.payload.clear();
    pending_.attachments.clear();
    ping_interval_ms_.store(0);
}

std::optional<std::chrono::milliseconds> SocketIoProtocol::client_ping_interval() const noexcept
{
    const std::int64_t ms = ping_interval_ms_.load();
    if (options_.engine_io != EngineIoVersion::V3 || ms <= 0) {
        return std::nullopt;
    }
    return std::chrono::milliseconds{ms};
}

bool SocketIoProtocol::subscribed(std::string_view name) const noexcept
{
    for (const std::string& wanted : events_) {
        if (wanted == name) {
            return true;
        }
    }
    return false;
}

bool SocketIoProtocol::on_link_up(detail::StreamLink& /*link*/,
                                  detail::FrameEmitter<Frame>& /*out*/) noexcept
{
    // Engine.IO v4: the server speaks first (open packet).
    return true;
}

bool SocketIoProtocol::on_message(detail::StreamLink& link, detail::LinkMessageKind kind,
                                  const std::string& message,
                                  detail::FrameEmitter<Frame>& out) noexcept
{
    try {
        if (attachments_left_ > 0) {
            // Only the pending event's attachments may come now.
            return kind == detail::LinkMessageKind::BINARY && on_attachment(message, out);
        }
        if (kind != detail::LinkMessageKind::TEXT || message.empty()) {
            return false;  // A binary message without a pending binary event.
        }
        const std::string_view text = message;
        switch (text.front()) {
        case '0':  // Engine.IO open.
            return on_open_packet(link, text);
        case '1':  // Engine.IO close.
            return false;
        case '2':  // Engine.IO ping (v4: the server pings).
            if (text.size() != 1 || !link.send_text("3")) {
                return false;
            }
            if (state_ == State::OPEN) {
                return out.emit(Frame{SocketIoFrameKind::HEARTBEAT, {}, {}, {}});
            }
            return true;
        case '3':  // Engine.IO pong (v3: the answer to the client's ping).
            if (options_.engine_io == EngineIoVersion::V3 && state_ == State::OPEN) {
                return out.emit(Frame{SocketIoFrameKind::HEARTBEAT, {}, {}, {}});
            }
            return true;
        case '6':  // Engine.IO noop.
            return true;
        case '4':  // Engine.IO message: one Socket.IO packet.
            return on_socket_packet(text.substr(1), out);
        default:
            return false;
        }
    } catch (...) {
        return false;
    }
}

// The server's pingInterval (a JSON integer member of the open packet), or
// nullopt if absent or not a plain integer.
std::optional<std::int64_t> open_packet_ping_interval(std::string_view open_json)
{
    constexpr std::string_view key = "\"pingInterval\"";
    const std::size_t at = open_json.find(key);
    if (at == std::string_view::npos || open_json.find(key, at + 1) != std::string_view::npos) {
        return std::nullopt;
    }
    std::size_t i = at + key.size();
    skip_ws(open_json, i);
    if (i >= open_json.size() || open_json[i] != ':') {
        return std::nullopt;
    }
    ++i;
    skip_ws(open_json, i);
    std::int64_t value = 0;
    std::size_t digits = 0;
    while (i < open_json.size() && open_json[i] >= '0' && open_json[i] <= '9' && digits < 10) {
        value = value * 10 + (open_json[i] - '0');
        ++i;
        ++digits;
    }
    if (digits == 0 || (i < open_json.size() && open_json[i] >= '0' && open_json[i] <= '9')) {
        return std::nullopt;
    }
    skip_ws(open_json, i);
    if (i >= open_json.size() || (open_json[i] != ',' && open_json[i] != '}')) {
        return std::nullopt;
    }
    return value;
}

bool SocketIoProtocol::on_open_packet(detail::StreamLink& link, std::string_view text)
{
    if (state_ != State::AWAIT_OPEN || text.size() < 2 || text[1] != '{') {
        return false;
    }
    state_ = State::AWAIT_CONNECT;
    if (options_.engine_io == EngineIoVersion::V3) {
        // The client keeps the connection alive: the interval is required.
        const std::optional<std::int64_t> interval = open_packet_ping_interval(text.substr(1));
        if (!interval || *interval < min_engine_io_ping_interval.count() ||
            *interval > max_engine_io_ping_interval.count()) {
            return false;
        }
        ping_interval_ms_.store(*interval);
        if (namespace_ == "/") {
            return true;  // v3: the server connects the root namespace itself.
        }
    }
    std::string connect = "40";
    if (namespace_ != "/") {
        connect += namespace_;
        connect += ',';
    }
    return link.send_text(connect);
}

bool SocketIoProtocol::on_attachment(const std::string& message, detail::FrameEmitter<Frame>& out)
{
    std::string_view bytes = message;
    if (options_.engine_io == EngineIoVersion::V3) {
        // Engine.IO v3 sends a binary message with its message-type byte.
        if (bytes.empty() || static_cast<unsigned char>(bytes.front()) != 0x04U) {
            return false;
        }
        bytes.remove_prefix(1);
    }
    if (pending_wanted_) {
        pending_.attachments.emplace_back(bytes.begin(), bytes.end());
    }
    --attachments_left_;
    if (attachments_left_ > 0 || !pending_wanted_) {
        return true;
    }
    pending_wanted_ = false;
    Frame frame{SocketIoFrameKind::EVENT, std::move(pending_.event_name), std::move(pending_.payload),
                std::move(pending_.attachments)};
    pending_.event_name.clear();
    pending_.payload.clear();
    pending_.attachments.clear();
    return out.emit(std::move(frame));
}

bool SocketIoProtocol::on_socket_packet(std::string_view packet, detail::FrameEmitter<Frame>& out)
{
    if (packet.empty()) {
        return false;
    }
    const char type = packet.front();
    std::string_view rest = packet.substr(1);
    // BINARY_EVENT: "<attachments>-" comes before the namespace.
    std::uint32_t attachments = 0;
    if (type == '5' && options_.binary_events) {
        std::size_t i = 0;
        while (i < rest.size() && rest[i] >= '0' && rest[i] <= '9' && i < 3) {
            attachments = attachments * 10 + static_cast<std::uint32_t>(rest[i] - '0');
            ++i;
        }
        if (i == 0 || i >= rest.size() || rest[i] != '-' || attachments == 0 ||
            attachments > max_socketio_attachments) {
            return false;
        }
        rest = rest.substr(i + 1);
    }
    std::string_view ns = "/";
    if (!rest.empty() && rest.front() == '/') {
        const std::size_t comma = rest.find(',');
        if (comma == std::string_view::npos) {
            ns = rest;
            rest = {};
        } else {
            ns = rest.substr(0, comma);
            rest = rest.substr(comma + 1);
        }
    }
    if (ns != namespace_) {
        // Another namespace: not ours to deliver. A binary event's
        // attachments still follow and are consumed unread.
        if (type == '5' && options_.binary_events) {
            attachments_left_ = attachments;
            pending_wanted_ = false;
        }
        return true;
    }
    switch (type) {
    case '0':  // CONNECT acknowledged.
        if (state_ != State::AWAIT_CONNECT) {
            return false;
        }
        state_ = State::OPEN;
        return out.emit(Frame{SocketIoFrameKind::CONNECTED, {}, {}, {}});
    case '2':    // EVENT.
    case '5': {  // BINARY_EVENT (options_.binary_events; checked above).
        if (type == '5' && !options_.binary_events) {
            return false;  // BINARY_EVENT not enabled: fail closed.
        }
        if (state_ != State::OPEN) {
            return false;
        }
        std::size_t i = 0;
        while (i < rest.size() && rest[i] >= '0' && rest[i] <= '9') {
            ++i;  // Acknowledgement id: the client never acknowledges.
        }
        std::optional<EventArray> event = parse_event_array(rest.substr(i), options_.binary_events);
        if (!event) {
            return false;
        }
        const bool wanted = subscribed(event->name);
        if (type == '5') {
            // The attachments follow, whether or not the event is delivered.
            attachments_left_ = attachments;
            pending_wanted_ = wanted;
            pending_.event_name = std::move(event->name);
            pending_.payload = std::move(event->payload);
            pending_.attachments.clear();
            return true;
        }
        if (!wanted) {
            return true;  // Not subscribed.
        }
        return out.emit(
            Frame{SocketIoFrameKind::EVENT, std::move(event->name), std::move(event->payload), {}});
    }
    case '3':  // ACK: never requested.
        return true;
    case '1':  // DISCONNECT by the server.
    case '4':  // CONNECT_ERROR.
    case '6':  // BINARY_ACK: never requested.
    default:
        return false;
    }
}

// ---------------------------------------------------------------------------
// WinWebSocketIoTransport
// ---------------------------------------------------------------------------

std::string_view to_string(EngineIoVersion v) noexcept
{
    switch (v) {
    case EngineIoVersion::V3:
        return "V3";
    case EngineIoVersion::V4:
        return "V4";
    }
    return "INVALID";
}

struct WinWebSocketIoTransport::Impl {
    StreamConfig config;
    TelemetrySink* sink;
    std::unique_ptr<detail::StreamConnector> connector;
    std::unique_ptr<RandomSource> random;
    FrameQueue<SocketIoFrame> queue;
    SocketIoProtocol protocol;
    std::unique_ptr<detail::StreamSupervisor<SocketIoFrame>> supervisor;

    Impl(const StreamConfig& c, SocketIoOptions options, TelemetrySink* s,
         std::unique_ptr<detail::StreamConnector> conn, std::unique_ptr<RandomSource> r)
        : config{c}, sink{s}, connector{std::move(conn)}, random{std::move(r)},
          queue{c.limits.receive_queue_frames,
                SocketIoFrame{SocketIoFrameKind::DISCONNECTED, {}, {}, {}}},
          protocol{options}
    {
        supervisor = std::make_unique<detail::StreamSupervisor<SocketIoFrame>>(
            *connector, protocol, queue,
            detail::SupervisorTimings{c.limits.keepalive_window,
                                      BackoffPolicy{c.limits.reconnect_base, c.limits.reconnect_cap,
                                                    c.limits.reconnect_attempts}},
            *random, sink);
    }

    ~Impl()
    {
        supervisor.reset();  // Joins the threads before anything they use goes.
    }
};

WinWebSocketIoTransport::WinWebSocketIoTransport(std::unique_ptr<Impl> impl) noexcept
    : impl_{std::move(impl)}
{}

WinWebSocketIoTransport::~WinWebSocketIoTransport() = default;

WinWebSocketIoTransport::CreateResult WinWebSocketIoTransport::create(const StreamConfig& config,
                                                                      TelemetrySink* sink) noexcept
{
    return create(config, SocketIoOptions{}, sink);
}

WinWebSocketIoTransport::CreateResult WinWebSocketIoTransport::create(const StreamConfig& config,
                                                                      SocketIoOptions options,
                                                                      TelemetrySink* sink) noexcept
{
    if (!limits_valid(config.limits) || config.uri.scheme != Scheme::WSS ||
        (options.engine_io != EngineIoVersion::V3 && options.engine_io != EngineIoVersion::V4)) {
        return StartupError{StartupErrorKind::INVALID_CONFIGURATION, 0};
    }
    std::uint32_t error = 0;
    std::unique_ptr<detail::StreamConnector> connector =
        detail::make_winhttp_stream_connector(config, error);
    if (!connector) {
        return StartupError{StartupErrorKind::SESSION_FAILED, error};
    }
    std::unique_ptr<RandomSource> random = make_system_random_source();
    if (!random) {
        return StartupError{StartupErrorKind::OUT_OF_MEMORY, 0};
    }
    std::unique_ptr<WinWebSocketIoTransport> transport =
        create_with(config, options, std::move(connector), std::move(random), sink);
    if (!transport) {
        return StartupError{StartupErrorKind::OUT_OF_MEMORY, 0};
    }
    return transport;
}

std::unique_ptr<WinWebSocketIoTransport>
WinWebSocketIoTransport::create_with(const StreamConfig& config,
                                     std::unique_ptr<detail::StreamConnector> connector,
                                     std::unique_ptr<RandomSource> random,
                                     TelemetrySink* sink) noexcept
{
    return create_with(config, SocketIoOptions{}, std::move(connector), std::move(random), sink);
}

std::unique_ptr<WinWebSocketIoTransport>
WinWebSocketIoTransport::create_with(const StreamConfig& config, SocketIoOptions options,
                                     std::unique_ptr<detail::StreamConnector> connector,
                                     std::unique_ptr<RandomSource> random,
                                     TelemetrySink* sink) noexcept
{
    if (!connector || !random ||
        (options.engine_io != EngineIoVersion::V3 && options.engine_io != EngineIoVersion::V4)) {
        return nullptr;
    }
    try {
        auto impl =
            std::make_unique<Impl>(config, options, sink, std::move(connector), std::move(random));
        return std::unique_ptr<WinWebSocketIoTransport>{
            new WinWebSocketIoTransport{std::move(impl)}};
    } catch (...) {
        return nullptr;
    }
}

SocketIoOpenStatus WinWebSocketIoTransport::open(const SocketIoSubscription& subscription) noexcept
{
    // Every check here runs before anything leaves the process.
    if (impl_->config.uri.scheme != Scheme::WSS || impl_->supervisor->running() ||
        !impl_->protocol.configure(subscription)) {
        return SocketIoOpenStatus::NOT_STARTED;
    }
    try {
        const Endpoint& uri = impl_->config.uri;
        std::size_t needed = uri.path_and_query.size() + 64;
        for (const SocketIoParameter& p : subscription.parameters) {
            needed += 2 + 3 * (p.name.size() + p.value.size());
        }
        SecretString target{needed};
        std::string& t = target.buffer();
        t.append(uri.path_and_query);
        for (const SocketIoParameter& p : subscription.parameters) {
            append_query_parameter(t, p.name, p.value);
        }
        append_query_parameter(
            t, "EIO", impl_->protocol.options().engine_io == EngineIoVersion::V3 ? "3" : "4");
        append_query_parameter(t, "transport", "websocket");
        if (!impl_->supervisor->start(std::move(target))) {
            return SocketIoOpenStatus::NOT_STARTED;
        }
        return SocketIoOpenStatus::STARTED;
    } catch (...) {
        return SocketIoOpenStatus::NOT_STARTED;
    }
}

std::optional<SocketIoFrame> WinWebSocketIoTransport::poll() noexcept
{
    return impl_->queue.pop();
}

void WinWebSocketIoTransport::close() noexcept
{
    impl_->supervisor->stop();
}

std::uint64_t WinWebSocketIoTransport::client_pings() const noexcept
{
    return impl_->supervisor->client_pings();
}

}  // namespace live_transport
