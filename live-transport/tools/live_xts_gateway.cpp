// live_xts_gateway: the XTS session gateway (Human Owner design approval
// 2026-10-07; include/live_transport/xts_gateway.hpp).
//
// The only process that logs in to XTS Interactive. Serves strategy binaries
// and the dashboard over a local named pipe until the stop time.
//
// Refuses to start, before any login, when:
//  - another gateway already serves the pipe;
//  - a strategy or dashboard binary is running (it holds its own session,
//    which this login would invalidate);
//  - --execute-gateway or a valid --auth-id is missing.
//
// usage: live_xts_gateway --execute-gateway --auth-id=<id> --base=<https uri>
//        --session-path=<p> --book-path=<p> [--pipe-name=<\\.\pipe\name>]
//        [--stop-time=HH:MM, default 15:45] [--restart] [--LT_KEY=value ...]
// --restart (watchdog only): skip the session-holder check, because the
// running binaries are already the gateway's clients.
// Credentials: STRATEGY_REST_APP_KEY / STRATEGY_REST_SECRET_KEY (removed from
// the environment when read).

#include <live_transport/crash_policy.hpp>
#include <live_transport/strategy_drill.hpp>
#include <live_transport/transport_config.hpp>
#include <live_transport/win_http_rest_transport.hpp>
#include <live_transport/xts_gateway.hpp>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <tlhelp32.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <thread>
#include <string>
#include <string_view>
#include <vector>

namespace {

using live_transport::XtsGateway;
using trading_platform::adapters::HttpResult;
using trading_platform::adapters::TransportFailure;

constexpr int exit_ok = 0;
constexpr int exit_refused = 2;
constexpr int exit_setup_failed = 3;

void write_line(std::FILE* stream, std::string_view line) noexcept
{
    char stamp[16] = {};
    const std::time_t now = std::time(nullptr);
    std::tm local{};
    if (localtime_s(&local, &now) == 0) {
        std::strftime(stamp, sizeof stamp, "%H:%M:%S ", &local);
    }
    std::fputs(stamp, stream);
    std::fwrite(line.data(), 1, line.size(), stream);
    std::fputc('\n', stream);
    std::fflush(stream);
}

std::optional<std::uint32_t> local_minute() noexcept
{
    const std::time_t now = std::time(nullptr);
    std::tm local{};
    if (now == static_cast<std::time_t>(-1) || localtime_s(&local, &now) != 0) {
        return std::nullopt;
    }
    return static_cast<std::uint32_t>(local.tm_hour * 60 + local.tm_min);
}

std::optional<std::uint32_t> parse_hhmm(std::string_view t) noexcept
{
    if (t.size() != 5 || t[2] != ':') {
        return std::nullopt;
    }
    const auto d = [&](std::size_t i) { return t[i] >= '0' && t[i] <= '9'; };
    if (!d(0) || !d(1) || !d(3) || !d(4)) {
        return std::nullopt;
    }
    const int h = (t[0] - '0') * 10 + (t[1] - '0');
    const int m = (t[3] - '0') * 10 + (t[4] - '0');
    if (h > 23 || m > 59) {
        return std::nullopt;
    }
    return static_cast<std::uint32_t>(h * 60 + m);
}

// Binaries that hold their own XTS session.
std::vector<std::string> running_session_holders() noexcept
{
    std::vector<std::string> found;
    try {
        // Strategy binaries and the dashboard mark a direct session themselves
        // (direct_xts_session_marked); the drills do not, so they are named here.
        const wchar_t* names[] = {L"live_strategy_drill.exe", L"live_canary_drill.exe",
                                  L"live_handshake_drill.exe"};
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snap == INVALID_HANDLE_VALUE) {
            found.emplace_back("PROCESS_LIST_UNAVAILABLE");
            return found;
        }
        PROCESSENTRY32W e{};
        e.dwSize = sizeof e;
        for (BOOL ok = Process32FirstW(snap, &e); ok; ok = Process32NextW(snap, &e)) {
            for (const wchar_t* n : names) {
                if (_wcsicmp(e.szExeFile, n) == 0) {
                    std::string ascii;
                    for (const wchar_t* p = n; *p != 0; ++p) {
                        ascii.push_back(static_cast<char>(*p));
                    }
                    found.push_back(ascii);
                }
            }
        }
        CloseHandle(snap);
        if (live_transport::direct_xts_session_marked()) {
            found.emplace_back("DIRECT_XTS_SESSION");
        }
    } catch (...) {
        found.emplace_back("PROCESS_LIST_UNAVAILABLE");
    }
    return found;
}

class StderrTelemetrySink final : public live_transport::TelemetrySink {
  public:
    void record(const live_transport::TelemetryRecord& record) noexcept override
    {
        try {
            write_line(stderr, "telemetry " + record.render());
        } catch (...) {
        }
    }
};

int run(int argc, char** argv)
{
    bool execute = false;
    bool restart = false;  // Watchdog restart: clients already use the gateway.
    std::optional<std::string> auth_id, base, session_path, book_path;
    std::wstring pipe_name{live_transport::gateway_default_pipe_name};
    std::uint32_t stop_minute = 15 * 60 + 45;
    live_transport::MapConfigSource flags;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        const std::size_t eq = arg.find('=');
        const std::string_view name = arg.substr(0, eq);
        const std::string_view value = eq == std::string_view::npos ? std::string_view{} : arg.substr(eq + 1);
        if (arg == "--execute-gateway") {
            execute = true;
        } else if (arg == "--restart") {
            restart = true;
        } else if (eq == std::string_view::npos) {
            write_line(stderr, "gateway refused: argument_error=MALFORMED");
            return exit_refused;
        } else if (name == "--auth-id") {
            auth_id = std::string{value};
        } else if (name == "--base") {
            base = std::string{value};
        } else if (name == "--session-path") {
            session_path = std::string{value};
        } else if (name == "--book-path") {
            book_path = std::string{value};
        } else if (name == "--pipe-name") {
            if (!value.starts_with("\\\\.\\pipe\\") || value.size() > 200) {
                write_line(stderr, "gateway refused: argument_error=INVALID_VALUE flag=--pipe-name");
                return exit_refused;
            }
            pipe_name.assign(value.begin(), value.end());
        } else if (name == "--stop-time") {
            const auto m = parse_hhmm(value);
            if (!m) {
                write_line(stderr, "gateway refused: argument_error=INVALID_VALUE flag=--stop-time");
                return exit_refused;
            }
            stop_minute = *m;
        } else if (name.starts_with("--LT_") && live_transport::is_protocol_identifier(name.substr(2))) {
            flags.set(std::string{name.substr(2)}, std::string{value});
        } else {
            write_line(stderr, "gateway refused: argument_error=UNKNOWN_ARGUMENT");
            return exit_refused;
        }
    }
    if (!execute || !auth_id || !live_transport::is_valid_auth_id(*auth_id)) {
        write_line(stderr, "gateway refused: guard=EXECUTE_FLAG_OR_AUTH_ID_MISSING");
        return exit_refused;
    }
    if (!base || !session_path || !book_path) {
        write_line(stderr, "gateway refused: argument_error=INCOMPLETE (--base --session-path --book-path)");
        return exit_refused;
    }

    // Before any login: no second gateway, no binary holding its own session.
    if (live_transport::open_gateway_pipe(pipe_name, std::chrono::milliseconds{0},
                                          std::chrono::milliseconds{1000})) {
        write_line(stderr, "gateway refused: state_error=GATEWAY_ALREADY_RUNNING");
        return exit_refused;
    }
    const std::vector<std::string> holders =
        restart ? std::vector<std::string>{} : running_session_holders();
    if (!holders.empty()) {
        std::string line = "gateway refused: state_error=SESSION_HOLDER_RUNNING processes=";
        for (std::size_t i = 0; i < holders.size(); ++i) {
            line += (i == 0 ? "" : ",") + holders[i];
        }
        write_line(stderr, line);
        write_line(stderr, "gateway: a login now would drop that binary's XTS session; stop it first");
        return exit_refused;
    }

    flags.set(std::string{live_transport::key_rest_base_uri}, *base);
    live_transport::EnvironmentConfigSource environment;
    const live_transport::LayeredConfigSource source{flags, environment};
    auto config = live_transport::load_gateway_config(source, *base, *session_path, *book_path);
    if (auto* e = std::get_if<live_transport::ConfigError>(&config)) {
        write_line(stderr, "gateway refused: config_error=" + std::string{to_string(e->kind)} + " key=" + e->key);
        return exit_setup_failed;
    }
    // Account limit (combined daily MTM loss cap): enforced when configured.
    if (source.get("LT_GW_RISK_LOSS_CAP")) {
        auto risk = live_transport::load_gateway_risk_config(source, *base);
        if (auto* e = std::get_if<live_transport::ConfigError>(&risk)) {
            write_line(stderr, "gateway refused: config_error=" + std::string{to_string(e->kind)} + " key=" + e->key);
            return exit_setup_failed;
        }
        std::get<live_transport::GatewayConfig>(config).risk =
            std::get<live_transport::GatewayRiskConfig>(std::move(risk));
    } else {
        write_line(stdout, "gateway WARNING: no LT_GW_RISK_LOSS_CAP - the account loss cap is NOT enforced");
    }
    auto rest_config = live_transport::load_rest_config(source);
    if (auto* e = std::get_if<live_transport::ConfigError>(&rest_config)) {
        write_line(stderr, "gateway refused: config_error=" + std::string{to_string(e->kind)} + " key=" + e->key);
        return exit_setup_failed;
    }
    auto taken = live_transport::take_drill_rest_credentials(live_transport::strategy_credential_names);
    if (auto* f = std::get_if<live_transport::DrillCredentialFailure>(&taken)) {
        write_line(stderr, "gateway refused: credential_error=" + std::string{to_string(f->kind)} +
                               " variable=" + std::string{f->variable});
        return exit_setup_failed;
    }
    StderrTelemetrySink sink;
    auto made = live_transport::WinHttpRestTransport::create(
        std::get<live_transport::RestConfig>(rest_config), &sink);
    if (auto* e = std::get_if<live_transport::StartupError>(&made)) {
        write_line(stderr, "gateway refused: startup_error=" + std::string{to_string(e->kind)});
        return exit_setup_failed;
    }
    auto upstream = std::get<std::unique_ptr<live_transport::WinHttpRestTransport>>(std::move(made));

    const auto seed = static_cast<std::uint64_t>(
        std::chrono::steady_clock::now().time_since_epoch().count()) ^
                      static_cast<std::uint64_t>(GetCurrentProcessId()) << 32;
    XtsGateway gateway{std::get<live_transport::GatewayConfig>(std::move(config)), *upstream,
                       std::get<live_transport::DrillRestCredentials>(std::move(taken)),
                       live_transport::system_drill_clock(),
                       [](std::string_view line) { write_line(stdout, line); }, seed};
    write_line(stdout, "gateway start stop_minute=" + std::to_string(stop_minute));
    if (!gateway.login()) {
        write_line(stdout, "gateway login FAILED at start; clients get NOT_SENT until a login passes "
                           "(retried at most once per re-login interval)");
    }

    // Account limit: files and clocks for the check, then a check every 5 s.
    gateway.set_risk_io(live_transport::GatewayRiskIo{
        [](std::string_view path) -> std::optional<std::string> {
            try {
                std::ifstream in{std::string{path}, std::ios::binary};
                if (!in) {
                    return std::nullopt;
                }
                std::ostringstream all;
                all << in.rdbuf();
                return all.str();
            } catch (...) {
                return std::nullopt;
            }
        },
        [](std::string_view path, std::string_view content) {
            try {
                const std::filesystem::path target{std::string{path}};
                std::filesystem::path temporary = target;
                temporary += ".tmp";
                {
                    std::ofstream out{temporary, std::ios::binary | std::ios::trunc};
                    out.write(content.data(), static_cast<std::streamsize>(content.size()));
                    if (!out.flush()) {
                        return false;
                    }
                }
                std::error_code ec;
                std::filesystem::rename(temporary, target, ec);
                return !ec;
            } catch (...) {
                return false;
            }
        },
        [] {
            char text[11] = {};
            const std::time_t now = std::time(nullptr);
            std::tm local{};
            if (localtime_s(&local, &now) == 0) {
                std::strftime(text, sizeof text, "%Y-%m-%d", &local);
            }
            return std::string{text};
        },
        [] {
            const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::system_clock::now().time_since_epoch())
                                .count();
            return ns < 0 ? std::uint64_t{0} : static_cast<std::uint64_t>(ns);
        }});
    std::thread{[&gateway, stop_minute] {
        for (;;) {
            const auto m = local_minute();
            if (!m || *m >= stop_minute) {
                return;
            }
            gateway.check_risk();
            std::this_thread::sleep_for(std::chrono::seconds{5});
        }
    }}.detach();

    const bool served = live_transport::serve_gateway_pipe(
        pipe_name,
        [&gateway](std::string_view payload) {
            const auto request = live_transport::decode_gateway_request(payload);
            if (!request) {
                return live_transport::encode_gateway_result(HttpResult{TransportFailure::NOT_SENT});
            }
            return live_transport::encode_gateway_result(gateway.handle(*request));
        },
        [stop_minute] {
            const auto m = local_minute();
            return !m || *m >= stop_minute;
        });
    if (!served) {
        write_line(stderr, "gateway refused: startup_error=PIPE_UNAVAILABLE");
        return exit_setup_failed;
    }
    const auto s = gateway.stats();
    write_line(stdout, "gateway stop logins=" + std::to_string(s.broker_logins) +
                           " broker_calls=" + std::to_string(s.broker_calls) +
                           " book_cache_hits=" + std::to_string(s.book_cache_hits) +
                           " retries=" + std::to_string(s.retries) +
                           " local_refusals=" + std::to_string(s.local_refusals));
    upstream->shutdown();
    // Client threads may still hold the gateway: end the process without
    // running destructors under them.
    std::fflush(nullptr);
    std::_Exit(exit_ok);
}

}  // namespace

int main(int argc, char** argv)
{
    live_transport::apply_process_crash_policy();
    // A stray Ctrl+C on the (hidden) console must not end the only XTS session
    // (seen 2026-10-07 12:29, exit 0xC000013A). It stops at its stop time; the
    // operator ends it with Stop-Process when needed.
    SetConsoleCtrlHandler(nullptr, TRUE);
    try {
        return run(argc, argv);
    } catch (...) {
        return exit_setup_failed;
    }
}
