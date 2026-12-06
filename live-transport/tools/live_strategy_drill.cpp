// live_strategy_drill: the 1-lot short option strategy drill binary
// (LIVE-TR-005; core TPLAT-082).
//
// Wires the process environment, the WinHTTP REST and feed transports, the
// master files, the local date, the wall clock (for the order tags only), and
// the standard streams into run_strategy_cli()
// (include/live_transport/strategy_drill.hpp), which holds all of the logic
// and is covered by the offline tests. Without --execute-strategy, --auth-id,
// and parameters inside the binding envelope the drill prints its refusal and
// exits with code 2 before reading any file or credential or creating any
// transport.
//
// Running it against a real endpoint is not authorized by LIVE-TR-005: it
// needs every precondition of TPLAT-044 section 9.4 and the TPLAT-065 run
// gate.

#include <live_transport/crash_policy.hpp>
#include <live_transport/strategy_drill.hpp>
#include <live_transport/win_dhan_feed_transport.hpp>
#include <live_transport/win_http_rest_transport.hpp>

#include <chrono>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

namespace {

using live_transport::DhanVocabulary;
using live_transport::DrillClock;
using live_transport::DrillCredentialFailure;
using live_transport::DrillRestCredentials;
using live_transport::MasterFileError;
using live_transport::RestConfig;
using live_transport::StartupError;
using live_transport::StreamConfig;
using live_transport::WinDhanFeedTransport;
using live_transport::WinHttpRestTransport;
using trading_platform::adapters::DhanFeedTransportPort;
using trading_platform::adapters::HttpTransportPort;

void write_line(std::FILE* stream, std::string_view line) noexcept
{
    std::fwrite(line.data(), 1, line.size(), stream);
    std::fputc('\n', stream);
    std::fflush(stream);
}

// Transport telemetry (already reduced to the H10 allow-list) goes to stderr.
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

class ProcessStrategyEnvironment final : public live_transport::StrategyEnvironment {
  public:
    const live_transport::ConfigSource& configuration() noexcept override { return environment_; }

    std::variant<DrillRestCredentials, DrillCredentialFailure>
    take_rest_credentials() noexcept override
    {
        return live_transport::take_drill_rest_credentials(
            live_transport::strategy_credential_names);
    }

    std::variant<WinDhanFeedTransport::Credentials, DrillCredentialFailure>
    take_feed_credentials() noexcept override
    {
        return live_transport::take_drill_feed_credentials(
            live_transport::strategy_credential_names);
    }

    std::variant<std::unique_ptr<HttpTransportPort>, StartupError>
    make_rest_transport(const RestConfig& config) noexcept override
    {
        auto created = WinHttpRestTransport::create(config, &sink_);
        if (auto* e = std::get_if<StartupError>(&created)) {
            return *e;
        }
        return std::unique_ptr<HttpTransportPort>{
            std::get<std::unique_ptr<WinHttpRestTransport>>(std::move(created))};
    }

    std::variant<std::unique_ptr<DhanFeedTransportPort>, StartupError>
    make_feed_transport(const StreamConfig& config, DhanVocabulary vocabulary,
                        WinDhanFeedTransport::Credentials credentials) noexcept override
    {
        auto created = WinDhanFeedTransport::create(config, std::move(vocabulary),
                                                    std::move(credentials), &sink_);
        if (auto* e = std::get_if<StartupError>(&created)) {
            return *e;
        }
        return std::unique_ptr<DhanFeedTransportPort>{
            std::get<std::unique_ptr<WinDhanFeedTransport>>(std::move(created))};
    }

    std::variant<std::string, MasterFileError> read_master(std::string_view path) noexcept override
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

    std::optional<std::string> run_date() noexcept override
    {
        const std::time_t now = std::time(nullptr);
        std::tm local{};
        if (now == static_cast<std::time_t>(-1) || localtime_s(&local, &now) != 0) {
            return std::nullopt;
        }
        char text[11] = {};
        if (std::strftime(text, sizeof text, "%Y-%m-%d", &local) != 10) {
            return std::nullopt;
        }
        try {
            return std::string{text, 10};
        } catch (...) {
            return std::nullopt;
        }
    }

    DrillClock& clock() noexcept override { return live_transport::system_drill_clock(); }

    std::uint64_t order_tag_seed() noexcept override
    {
        const auto since_epoch = std::chrono::system_clock::now().time_since_epoch();
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(since_epoch).count();
        return ms < 0 ? 0U : static_cast<std::uint64_t>(ms);
    }

    void out(std::string_view line) noexcept override { write_line(stdout, line); }
    void err(std::string_view line) noexcept override { write_line(stderr, line); }

  private:
    live_transport::EnvironmentConfigSource environment_;
    StderrTelemetrySink sink_;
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
        return live_transport::strategy_exit_setup_failed;
    }
    ProcessStrategyEnvironment environment;
    return live_transport::run_strategy_cli(args, environment);
}
