// live_risk_dashboard: the read-only live positions and risk surveillance
// console (LIVE-TR-007).
//
// Wires the process environment, the WinHTTP REST transport, the master and
// spot files, the wall clock, the keyboard ('q'), Ctrl+C, and the console into
// run_risk_dashboard_cli() (include/live_transport/risk_dashboard.hpp), which
// holds all of the logic and is covered by the offline tests. Without
// --execute-dashboard and --auth-id the dashboard prints its refusal and exits
// with code 2 before reading any file or credential or creating any transport.
//
// The dashboard composes no order request: one session login, then GETs of
// positions and balance only. Transport telemetry is not printed (it would
// break up the console frame). With --html-out, the same view is also written
// to that file as a self-reloading HTML page; nothing else is written.
//
// Running it against a real endpoint is not authorized by LIVE-TR-007: it needs
// its own run gate (ADR-0005 H11).

#include <live_transport/crash_policy.hpp>
#include <live_transport/risk_dashboard.hpp>
#include <live_transport/win_http_rest_transport.hpp>
#include <live_transport/xts_gateway.hpp>

#include <windows.h>

#include <conio.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

using live_transport::DrillClock;
using live_transport::DrillCredentialFailure;
using live_transport::DrillRestCredentials;
using live_transport::MasterFileError;
using live_transport::RestConfig;
using live_transport::StartupError;
using live_transport::WinHttpRestTransport;
using trading_platform::adapters::DhanFeedTransportPort;
using trading_platform::adapters::HttpTransportPort;

constexpr std::size_t max_spot_file_bytes = 1U << 20;

std::atomic<bool> g_stop{false};

BOOL WINAPI on_console_control(DWORD type) noexcept
{
    if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT || type == CTRL_CLOSE_EVENT) {
        g_stop.store(true);
        return TRUE;
    }
    return FALSE;
}

// True if the console accepted virtual terminal sequences.
bool enable_ansi() noexcept
{
    const HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD mode = 0;
    if (out == INVALID_HANDLE_VALUE || out == nullptr || GetConsoleMode(out, &mode) == 0) {
        return false;
    }
    return SetConsoleMode(out, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING) != 0;
}

void write_text(std::FILE* stream, std::string_view text) noexcept
{
    std::fwrite(text.data(), 1, text.size(), stream);
    std::fflush(stream);
}

class ProcessRiskEnvironment final : public live_transport::RiskEnvironment {
  public:
    const live_transport::ConfigSource& configuration() noexcept override { return environment_; }

    std::variant<DrillRestCredentials, DrillCredentialFailure>
    take_rest_credentials() noexcept override
    {
        // Gateway mode: the gateway answers the session call; no key is read.
        if (live_transport::gateway_mode_requested()) {
            if (auto placeholder = live_transport::gateway_placeholder_credentials()) {
                return std::move(*placeholder);
            }
            return DrillCredentialFailure{live_transport::DrillCredentialError::ENVIRONMENT_ERROR,
                                          live_transport::env_transport};
        }
        return live_transport::take_drill_rest_credentials(live_transport::risk_credential_names);
    }

    std::variant<std::unique_ptr<HttpTransportPort>, StartupError>
    make_rest_transport(const RestConfig& config) noexcept override
    {
        // Gateway mode: every broker call goes through the gateway's pipe; never
        // a direct connection (its login would end the gateway's session).
        if (live_transport::gateway_mode_requested()) {
            if (auto gateway = live_transport::make_gateway_client_transport()) {
                return gateway;
            }
            return StartupError{live_transport::StartupErrorKind::OUT_OF_MEMORY, 0};
        }
        // Direct mode: this process holds its own XTS session; the gateway must not start.
        live_transport::mark_direct_xts_session();
        auto created = WinHttpRestTransport::create(config, nullptr);
        if (auto* e = std::get_if<StartupError>(&created)) {
            return *e;
        }
        return std::unique_ptr<HttpTransportPort>{
            std::get<std::unique_ptr<WinHttpRestTransport>>(std::move(created))};
    }

    std::variant<live_transport::WinDhanFeedTransport::Credentials, DrillCredentialFailure>
    take_feed_credentials() noexcept override
    {
        return live_transport::take_drill_feed_credentials(live_transport::risk_credential_names);
    }

    std::variant<std::unique_ptr<DhanFeedTransportPort>, StartupError>
    make_feed_transport(const live_transport::StreamConfig& config, live_transport::DhanVocabulary vocabulary,
                        live_transport::WinDhanFeedTransport::Credentials credentials) noexcept override
    {
        auto created = live_transport::WinDhanFeedTransport::create(config, std::move(vocabulary),
                                                                    std::move(credentials), nullptr);
        if (auto* e = std::get_if<StartupError>(&created)) {
            return *e;
        }
        return std::unique_ptr<DhanFeedTransportPort>{
            std::get<std::unique_ptr<live_transport::WinDhanFeedTransport>>(std::move(created))};
    }

    std::variant<std::string, MasterFileError> read_master(std::string_view path) noexcept override
    {
        return read_file(path, live_transport::max_master_bytes);
    }

    std::optional<live_transport::SpotFile> read_spot_file(std::string_view path) noexcept override
    {
        try {
            const std::filesystem::path p{std::string{path}};
            std::error_code ec;
            const auto written = std::filesystem::last_write_time(p, ec);
            if (ec) {
                return std::nullopt;
            }
            auto content = read_file(path, max_spot_file_bytes);
            auto* text = std::get_if<std::string>(&content);
            if (text == nullptr) {
                return std::nullopt;
            }
            const auto age = std::chrono::duration_cast<std::chrono::seconds>(
                std::filesystem::file_time_type::clock::now() - written);
            return live_transport::SpotFile{std::move(*text), age};
        } catch (...) {
            return std::nullopt;
        }
    }

    std::int64_t now_utc_ns() noexcept override
    {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(
                   std::chrono::system_clock::now().time_since_epoch())
            .count();
    }

    DrillClock& clock() noexcept override { return live_transport::system_drill_clock(); }

    bool wait_for_stop(std::chrono::milliseconds d) noexcept override
    {
        const auto deadline = std::chrono::steady_clock::now() + d;
        for (;;) {
            if (g_stop.load()) {
                return true;
            }
            while (_kbhit() != 0) {
                const int c = _getch();
                if (c == 'q' || c == 'Q') {
                    return true;
                }
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                return false;
            }
            try {
                std::this_thread::sleep_for(std::chrono::milliseconds{50});
            } catch (...) {
            }
        }
    }

    void present(std::string_view frame) noexcept override { write_text(stdout, frame); }

    // Writes "<path>.tmp", then renames it over `path` (replacing it), so a
    // browser reloading the page never reads half of it.
    bool write_snapshot(std::string_view path, std::string_view content) noexcept override
    {
        try {
            const std::filesystem::path target{std::string{path}};
            std::filesystem::path temporary = target;
            temporary += ".tmp";
            {
                std::ofstream out{temporary, std::ios::binary | std::ios::trunc};
                if (!out) {
                    return false;
                }
                out.write(content.data(), static_cast<std::streamsize>(content.size()));
                out.flush();
                if (!out) {
                    return false;
                }
            }
            // A browser reading the page holds it for a moment: retry the
            // replace briefly instead of failing the frame (2026-10-07).
            std::error_code ec;
            for (int attempt = 0; attempt < 10; ++attempt) {
                std::filesystem::rename(temporary, target, ec);
                if (!ec) {
                    return true;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds{50});
            }
            return false;
        } catch (...) {
            return false;
        }
    }

    void err(std::string_view line) noexcept override
    {
        write_text(stderr, line);
        write_text(stderr, "\n");
    }

  private:
    static std::variant<std::string, MasterFileError> read_file(std::string_view path,
                                                                std::size_t max_bytes) noexcept
    {
        try {
            std::ifstream in{std::string{path}, std::ios::binary | std::ios::ate};
            if (!in) {
                return MasterFileError::NOT_FOUND;
            }
            const std::streamoff size = in.tellg();
            if (size < 0) {
                return MasterFileError::READ_FAILED;
            }
            if (static_cast<std::uint64_t>(size) > max_bytes) {
                return MasterFileError::TOO_LARGE;
            }
            std::string content(static_cast<std::size_t>(size), '\0');
            in.seekg(0);
            if (!in.read(content.data(), size)) {
                return MasterFileError::READ_FAILED;
            }
            return content;
        } catch (...) {
            return MasterFileError::OUT_OF_MEMORY;
        }
    }

    live_transport::EnvironmentConfigSource environment_;
};

}  // namespace

int main(int argc, char** argv)
{
    live_transport::apply_process_crash_policy();
    std::vector<std::string_view> args;
    try {
        for (int i = 1; i < argc; ++i) {
            args.emplace_back(argv[i]);
        }
    } catch (...) {
        return live_transport::risk_exit_setup_failed;
    }
    SetConsoleCtrlHandler(on_console_control, TRUE);
    // Without a terminal that takes escape sequences, the frame is drawn plain.
    const bool plain_requested =
        std::find(args.begin(), args.end(), live_transport::flag_no_ansi) != args.end();
    if (!plain_requested && !enable_ansi()) {
        try {
            args.emplace_back(live_transport::flag_no_ansi);
        } catch (...) {
            return live_transport::risk_exit_setup_failed;
        }
    }
    ProcessRiskEnvironment environment;
    return live_transport::run_risk_dashboard_cli(args, environment);
}
