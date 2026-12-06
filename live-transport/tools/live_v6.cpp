// live_v6: the V6 ITM spike layer as one resident process for the day (LIVE-TR-020).
// Own Dhan feed -> signal engine -> ITM scalp executor -> session gateway pipe, in
// one loop with no process launch or file poll between a tick and an order.
// See include/live_transport/v6_live.hpp.

#include <live_transport/crash_policy.hpp>
#include <live_transport/v6_live.hpp>
#include <live_transport/win_http_rest_transport.hpp>
#include <live_transport/xts_gateway.hpp>

#include <windows.h>
#include <timeapi.h>
#include <conio.h>

#include <chrono>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace {

using live_transport::DrillClock;
using live_transport::DrillCredentialFailure;
using live_transport::DrillRestCredentials;
using live_transport::MasterFileError;
using live_transport::RestConfig;
using live_transport::StartupError;
using live_transport::WinHttpRestTransport;
using trading_platform::adapters::HttpTransportPort;

void write_line(std::FILE* stream, std::string_view line) noexcept
{
    std::fwrite(line.data(), 1, line.size(), stream);
    std::fputc('\n', stream);
    std::fflush(stream);
}

class StderrTelemetrySink final : public live_transport::TelemetrySink {
  public:
    void record(const live_transport::TelemetryRecord& record) noexcept override
    {
        try {
            std::string line = "telemetry ";
            line.append(record.render());
            write_line(stderr, line);
        } catch (...) {
        }
    }
};

std::optional<std::tm> local_now() noexcept
{
    const std::time_t now = std::time(nullptr);
    std::tm local{};
    if (now == static_cast<std::time_t>(-1) || localtime_s(&local, &now) != 0) {
        return std::nullopt;
    }
    return local;
}

class ProcessCondorEnvironment final : public live_transport::CaptureEnvironment {
  public:
    // x (or X) typed in this console; other keys are ignored. Never blocks.
    bool operator_exit_requested() noexcept override
    {
        while (_kbhit() != 0) {
            const int c = _getch();
            if (c == 'x' || c == 'X') {
                exit_requested_ = true;
            }
        }
        return exit_requested_;
    }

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
        return live_transport::take_drill_rest_credentials(
            live_transport::strategy_credential_names);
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
        auto created = WinHttpRestTransport::create(config, &sink_);
        if (auto* e = std::get_if<StartupError>(&created)) {
            return *e;
        }
        return std::unique_ptr<HttpTransportPort>{
            std::get<std::unique_ptr<WinHttpRestTransport>>(std::move(created))};
    }

    std::variant<std::string, MasterFileError> read_file(std::string_view path) noexcept override
    {
        try {
            std::error_code ec;
            if (!std::filesystem::exists(std::filesystem::path{std::string{path}}, ec)) {
                return MasterFileError::NOT_FOUND;
            }
            std::ifstream in{std::string{path}, std::ios::binary | std::ios::ate};
            if (!in) {
                return MasterFileError::READ_FAILED;  // Locked by the writer: retried.
            }
            const std::streamoff size = in.tellg();
            if (size < 0) {
                return MasterFileError::READ_FAILED;
            }
            if (static_cast<std::uint64_t>(size) > live_transport::max_master_bytes) {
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

    bool write_file_atomic(std::string_view path, std::string_view content) noexcept override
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
            std::error_code ec;
            std::filesystem::rename(temporary, target, ec);  // Replaces an existing file.
            return !ec;
        } catch (...) {
            return false;
        }
    }

    std::optional<std::string> run_date() noexcept override
    {
        const std::optional<std::tm> local = local_now();
        if (!local) {
            return std::nullopt;
        }
        char text[11] = {};
        if (std::strftime(text, sizeof text, "%Y-%m-%d", &*local) != 10) {
            return std::nullopt;
        }
        try {
            return std::string{text, 10};
        } catch (...) {
            return std::nullopt;
        }
    }

    std::optional<std::uint32_t> local_minute() noexcept override
    {
        const std::optional<std::tm> local = local_now();
        if (!local) {
            return std::nullopt;
        }
        return static_cast<std::uint32_t>(local->tm_hour * 60 + local->tm_min);
    }

    std::uint64_t utc_now_ns() noexcept override
    {
        const auto since_epoch = std::chrono::system_clock::now().time_since_epoch();
        const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(since_epoch).count();
        return ns < 0 ? 0U : static_cast<std::uint64_t>(ns);
    }

    DrillClock& clock() noexcept override { return live_transport::system_drill_clock(); }

    std::uint64_t order_tag_seed() noexcept override
    {
        const auto since_epoch = std::chrono::system_clock::now().time_since_epoch();
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(since_epoch).count();
        return ms < 0 ? 0U : static_cast<std::uint64_t>(ms) * 100U;
    }

    void out(std::string_view line) noexcept override { write_line(stdout, line); }
    void err(std::string_view line) noexcept override { write_line(stderr, line); }

  private:
    bool exit_requested_{false};
    live_transport::EnvironmentConfigSource environment_;
    StderrTelemetrySink sink_;
};


// The feed credentials come from the runner (it reads them from its local environment file and never
// generates a token: one active Dhan token per client, the recorder's).
inline constexpr live_transport::DrillCredentialNames v6_feed_credential_names{
    "V6_UNUSED_REST_A", "V6_UNUSED_REST_B", "V6_FEED_TOKEN", "V6_FEED_CLIENT_ID"};

class ProcessV6Host final : public live_transport::V6Host {
  public:
    ProcessV6Host() noexcept { timeBeginPeriod(1); }  // 1 ms Sleep granularity for idle().
    ~ProcessV6Host() override
    {
        close_feed();
        timeEndPeriod(1);
    }
    ProcessV6Host(const ProcessV6Host&) = delete;
    ProcessV6Host& operator=(const ProcessV6Host&) = delete;

    std::variant<live_transport::WinDhanFeedTransport::Credentials, DrillCredentialFailure>
    take_feed_credentials() noexcept override
    {
        return live_transport::take_drill_feed_credentials(v6_feed_credential_names);
    }

    bool open_feed(const live_transport::StreamConfig& config, live_transport::DhanVocabulary vocabulary,
                   live_transport::WinDhanFeedTransport::Credentials credentials,
                   std::span<const trading_platform::adapters::DhanFeedSubscription> subscriptions) noexcept override
    {
        auto created = live_transport::WinDhanFeedTransport::create(config, std::move(vocabulary),
                                                                    std::move(credentials), &sink_);
        if (std::holds_alternative<StartupError>(created)) {
            return false;
        }
        feed_ = std::get<std::unique_ptr<live_transport::WinDhanFeedTransport>>(std::move(created));
        return feed_->open_many(subscriptions) == trading_platform::adapters::DhanFeedOpenStatus::STARTED;
    }

    std::optional<trading_platform::adapters::DhanFeedFrame> poll_feed() noexcept override
    {
        return feed_ ? feed_->poll() : std::nullopt;
    }

    void close_feed() noexcept override
    {
        if (feed_) {
            feed_->close();
            feed_.reset();
        }
    }

    std::int64_t ist_ms() noexcept override
    {
        SYSTEMTIME t{};
        GetLocalTime(&t);  // The PC runs on IST, as every engine's exit time assumes.
        return ((static_cast<std::int64_t>(t.wHour) * 60 + t.wMinute) * 60 + t.wSecond) * 1000 + t.wMilliseconds;
    }

    void idle() noexcept override { Sleep(1); }

  private:
    StderrTelemetrySink sink_;
    std::unique_ptr<live_transport::WinDhanFeedTransport> feed_;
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
        return live_transport::condor_exit_setup_failed;
    }
    ProcessCondorEnvironment environment;
    ProcessV6Host host;
    return live_transport::run_v6_cli(args, environment, host);
}
