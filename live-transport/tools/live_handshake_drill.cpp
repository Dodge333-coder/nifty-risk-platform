// live_handshake_drill: the off-hours handshake drill binary (LIVE-TR-002).
//
// Wires the process environment, the WinHTTP transports, and the standard
// streams into run_drill_cli() (include/live_transport/handshake_drill.hpp),
// which holds all of the logic and is covered by the offline tests. Without
// --execute-drill and --auth-id the drill prints its usage and exits with
// code 2 before reading any credential or creating any transport.
//
// Running it against a real endpoint is not authorized by LIVE-TR-002: it
// needs the ADR-0005 H11 sequence, a ruling on ADR-0005 open question 1, and
// its own Gate 0.

#include <live_transport/crash_policy.hpp>
#include <live_transport/handshake_drill.hpp>
#include <live_transport/win_http_rest_transport.hpp>

#include <cstdio>
#include <string_view>
#include <vector>

namespace {

using live_transport::DhanVocabulary;
using live_transport::DrillClock;
using live_transport::DrillCredentialFailure;
using live_transport::DrillRestCredentials;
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

class ProcessDrillEnvironment final : public live_transport::DrillEnvironment {
  public:
    const live_transport::ConfigSource& configuration() noexcept override { return environment_; }

    std::variant<DrillRestCredentials, DrillCredentialFailure> take_rest_credentials() noexcept override
    {
        return live_transport::take_drill_rest_credentials(live_transport::drill_credential_names);
    }

    std::variant<WinDhanFeedTransport::Credentials, DrillCredentialFailure>
    take_feed_credentials() noexcept override
    {
        return live_transport::take_drill_feed_credentials(live_transport::drill_credential_names);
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
        auto created =
            WinDhanFeedTransport::create(config, std::move(vocabulary), std::move(credentials), &sink_);
        if (auto* e = std::get_if<StartupError>(&created)) {
            return *e;
        }
        return std::unique_ptr<DhanFeedTransportPort>{
            std::get<std::unique_ptr<WinDhanFeedTransport>>(std::move(created))};
    }

    DrillClock& clock() noexcept override { return live_transport::system_drill_clock(); }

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
        return live_transport::drill_exit_setup_failed;
    }
    ProcessDrillEnvironment environment;
    return live_transport::run_drill_cli(args, environment);
}
