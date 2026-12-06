// Named-pipe ends of the XTS session gateway (include/live_transport/xts_gateway.hpp).
// Local only: remote clients are rejected and the pipe's access list grants
// the owner and SYSTEM only.

#include <live_transport/xts_gateway.hpp>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <sddl.h>

#include <memory>
#include <string>
#include <thread>

namespace live_transport {

namespace {

using std::chrono::milliseconds;

class Event {
  public:
    Event() noexcept : h_{CreateEventW(nullptr, TRUE, FALSE, nullptr)} {}
    ~Event()
    {
        if (h_ != nullptr) {
            CloseHandle(h_);
        }
    }
    Event(const Event&) = delete;
    Event& operator=(const Event&) = delete;
    [[nodiscard]] HANDLE get() const noexcept { return h_; }

  private:
    HANDLE h_;
};

// Moves exactly `size` bytes (read or write) within `timeout`; false otherwise
// (the pending I/O is cancelled before returning).
bool transfer(HANDLE pipe, bool write, char* data, DWORD size, milliseconds timeout) noexcept
{
    Event event;
    if (event.get() == nullptr) {
        return false;
    }
    DWORD done_total = 0;
    const ULONGLONG deadline = GetTickCount64() + static_cast<ULONGLONG>(timeout.count());
    while (done_total < size) {
        OVERLAPPED ov{};
        ov.hEvent = event.get();
        ResetEvent(event.get());
        DWORD done = 0;
        const BOOL ok = write ? WriteFile(pipe, data + done_total, size - done_total, nullptr, &ov)
                              : ReadFile(pipe, data + done_total, size - done_total, nullptr, &ov);
        if (!ok && GetLastError() != ERROR_IO_PENDING) {
            return false;
        }
        const ULONGLONG now = GetTickCount64();
        const DWORD wait = now >= deadline ? 0 : static_cast<DWORD>(deadline - now);
        if (WaitForSingleObject(event.get(), wait) != WAIT_OBJECT_0) {
            CancelIoEx(pipe, &ov);
            GetOverlappedResult(pipe, &ov, &done, TRUE);
            return false;
        }
        if (!GetOverlappedResult(pipe, &ov, &done, FALSE) || done == 0) {
            return false;
        }
        done_total += done;
    }
    return true;
}

class PipeChannel final : public FrameChannel {
  public:
    PipeChannel(HANDLE pipe, milliseconds timeout, bool server) noexcept
        : pipe_{pipe}, timeout_{timeout}, server_{server}
    {
    }
    ~PipeChannel() override
    {
        if (pipe_ != INVALID_HANDLE_VALUE) {
            if (server_) {
                FlushFileBuffers(pipe_);
                DisconnectNamedPipe(pipe_);
            }
            CloseHandle(pipe_);
        }
    }
    PipeChannel(const PipeChannel&) = delete;
    PipeChannel& operator=(const PipeChannel&) = delete;

    bool write_frame(std::string_view payload) noexcept override
    {
        if (payload.size() > gateway_max_frame_bytes) {
            return false;
        }
        try {
            std::string frame;
            frame.reserve(payload.size() + 4);
            const auto n = static_cast<std::uint32_t>(payload.size());
            for (int i = 0; i < 4; ++i) {
                frame.push_back(static_cast<char>((n >> (8 * i)) & 0xFFU));
            }
            frame.append(payload);
            const bool ok =
                transfer(pipe_, true, frame.data(), static_cast<DWORD>(frame.size()), timeout_);
            secure_wipe(frame);
            return ok;
        } catch (...) {
            return false;
        }
    }

    std::optional<std::string> read_frame() noexcept override
    {
        try {
            char head[4] = {};
            if (!transfer(pipe_, false, head, 4, timeout_)) {
                return std::nullopt;
            }
            std::uint32_t n = 0;
            for (int i = 0; i < 4; ++i) {
                n |= static_cast<std::uint32_t>(static_cast<unsigned char>(head[i])) << (8 * i);
            }
            if (n > gateway_max_frame_bytes) {
                return std::nullopt;
            }
            std::string payload(n, '\0');
            if (n > 0 && !transfer(pipe_, false, payload.data(), n, timeout_)) {
                secure_wipe(payload);
                return std::nullopt;
            }
            return payload;
        } catch (...) {
            return std::nullopt;
        }
    }

  private:
    HANDLE pipe_;
    milliseconds timeout_;
    bool server_;
};

}  // namespace

std::unique_ptr<FrameChannel> open_gateway_pipe(std::wstring_view name, milliseconds connect_timeout,
                                                milliseconds read_timeout) noexcept
{
    try {
        const std::wstring path{name};
        const ULONGLONG deadline = GetTickCount64() + static_cast<ULONGLONG>(connect_timeout.count());
        for (;;) {
            HANDLE pipe = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                      OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
            if (pipe != INVALID_HANDLE_VALUE) {
                return std::make_unique<PipeChannel>(pipe, read_timeout, false);
            }
            const DWORD error = GetLastError();
            const ULONGLONG now = GetTickCount64();
            if (now >= deadline) {
                return nullptr;
            }
            const DWORD left = static_cast<DWORD>(deadline - now);
            if (error == ERROR_PIPE_BUSY) {
                WaitNamedPipeW(path.c_str(), left);
            } else {
                Sleep(left < 100 ? left : 100);  // Not there yet (gateway starting).
            }
        }
    } catch (...) {
        return nullptr;
    }
}

namespace {

std::optional<std::wstring> read_env(std::string_view name)
{
    const std::wstring wname{name.begin(), name.end()};
    wchar_t buffer[512] = {};
    const DWORD n = GetEnvironmentVariableW(wname.c_str(), buffer, 512);
    if (n == 0 || n >= 512) {
        return std::nullopt;
    }
    return std::wstring{buffer, n};
}

}  // namespace

namespace {
constexpr const wchar_t* direct_session_marker = L"Local\\xts_direct_session_marker";
}  // namespace

void mark_direct_xts_session() noexcept
{
    // Kept open for the life of the process (the OS closes it at exit).
    static const HANDLE marker = CreateMutexW(nullptr, FALSE, direct_session_marker);
    (void)marker;
}

bool direct_xts_session_marked() noexcept
{
    HANDLE h = OpenMutexW(SYNCHRONIZE, FALSE, direct_session_marker);
    if (h == nullptr) {
        return false;
    }
    CloseHandle(h);
    return true;
}

bool gateway_mode_requested() noexcept
{
    try {
        const auto v = read_env(env_transport);
        return v && *v == L"gateway";
    } catch (...) {
        return false;
    }
}

std::optional<DrillRestCredentials> gateway_placeholder_credentials() noexcept
{
    auto a = Credential::create("GATEWAY");
    auto b = Credential::create("GATEWAY");
    if (!a || !b) {
        return std::nullopt;
    }
    return DrillRestCredentials{std::move(*a), std::move(*b)};
}

std::unique_ptr<trading_platform::adapters::HttpTransportPort> make_gateway_client_transport() noexcept
{
    try {
        std::wstring name{gateway_default_pipe_name};
        if (const auto v = read_env(env_gateway_pipe); v && v->starts_with(L"\\\\.\\pipe\\")) {
            name = *v;
        }
        return std::make_unique<GatewayClientTransport>([name] {
            return open_gateway_pipe(name, gateway_client_connect_timeout,
                                     gateway_client_read_timeout);
        });
    } catch (...) {
        return nullptr;
    }
}

bool serve_gateway_pipe(std::wstring_view name,
                        const std::function<std::string(std::string_view payload)>& on_request,
                        const std::function<bool()>& stop) noexcept
{
    try {
        PSECURITY_DESCRIPTOR sd = nullptr;
        // Protected DACL: owner (the user running the gateway) and SYSTEM only.
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;;GA;;;OW)(A;;GA;;;SY)",
                                                                  SDDL_REVISION_1, &sd, nullptr)) {
            return false;
        }
        SECURITY_ATTRIBUTES sa{sizeof sa, sd, FALSE};
        const std::wstring path{name};
        auto handler = std::make_shared<std::function<std::string(std::string_view)>>(on_request);
        bool first = true;
        // The first instance is always created (FILE_FLAG_FIRST_PIPE_INSTANCE),
        // so a second gateway is refused even when it would stop at once.
        while (first || !stop()) {
            const DWORD open_mode =
                PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | (first ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0);
            HANDLE pipe = CreateNamedPipeW(
                path.c_str(), open_mode,
                PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                PIPE_UNLIMITED_INSTANCES, 1U << 16, 1U << 16, 0, &sa);
            if (pipe == INVALID_HANDLE_VALUE) {
                if (first) {
                    LocalFree(sd);
                    return false;  // Another gateway already serves this name.
                }
                Sleep(100);
                continue;
            }
            first = false;
            if (stop()) {
                CloseHandle(pipe);
                break;
            }
            Event event;
            OVERLAPPED ov{};
            ov.hEvent = event.get();
            bool connected = false;
            if (ConnectNamedPipe(pipe, &ov)) {
                connected = true;
            } else if (GetLastError() == ERROR_PIPE_CONNECTED) {
                connected = true;
            } else if (GetLastError() == ERROR_IO_PENDING) {
                while (!stop()) {
                    if (WaitForSingleObject(event.get(), 250) == WAIT_OBJECT_0) {
                        DWORD ignored = 0;
                        connected = GetOverlappedResult(pipe, &ov, &ignored, FALSE) != 0;
                        break;
                    }
                }
                if (!connected) {
                    CancelIoEx(pipe, &ov);
                    DWORD ignored = 0;
                    GetOverlappedResult(pipe, &ov, &ignored, TRUE);
                }
            }
            if (!connected) {
                CloseHandle(pipe);
                continue;
            }
            // One thread per client; it ends when the client goes away.
            std::thread{[pipe, handler]() {
                PipeChannel channel{pipe, milliseconds{24LL * 3600 * 1000}, true};
                for (;;) {
                    std::optional<std::string> request = channel.read_frame();
                    if (!request) {
                        return;
                    }
                    std::string reply = (*handler)(*request);
                    secure_wipe(*request);
                    const bool ok = channel.write_frame(reply);
                    secure_wipe(reply);
                    if (!ok) {
                        return;
                    }
                }
            }}.detach();
        }
        LocalFree(sd);
        return true;
    } catch (...) {
        return false;
    }
}

}  // namespace live_transport
