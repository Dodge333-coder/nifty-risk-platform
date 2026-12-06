// live_xts_md_feed: the read-only XTS market-data feed session binary
// (LIVE-TR-008).
//
// Wires the process environment, the WinHTTP transports, and the standard
// streams into run_xts_md_cli() (include/live_transport/xts_md_feed.hpp),
// which holds all of the logic and is covered by the offline tests. Without
// --execute-feed and --auth-id the tool prints its usage and exits with code
// 2 before reading any credential or creating any transport.
//
// Running it against a real endpoint is not authorized by LIVE-TR-008: the
// first real market-data session is the TPLAT-088 run gate.

#include <live_transport/crash_policy.hpp>
#include <live_transport/win_http_rest_transport.hpp>
#include <live_transport/win_websocket_io_transport.hpp>
#include <live_transport/xts_md_feed.hpp>

#include <cstdio>
#include <string_view>
#include <vector>

namespace {

using live_transport::DrillClock;
using live_transport::DrillCredentialFailure;
using live_transport::DrillRestCredentials;
using live_transport::RestConfig;
using live_transport::SocketIoOptions;
using live_transport::StartupError;
using live_transport::StreamConfig;
using live_transport::WinHttpRestTransport;
using live_transport::WinWebSocketIoTransport;
using trading_platform::adapters::HttpTransportPort;
using trading_platform::adapters::SocketIoTransportPort;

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

class ProcessXtsMdEnvironment final : public live_transport::XtsMdEnvironment {
  public:
    const live_transport::ConfigSource& configuration() noexcept override { return environment_; }

    std::variant<DrillRestCredentials, DrillCredentialFailure> take_credentials() noexcept override
    {
        return live_transport::take_drill_rest_credentials(live_transport::xts_md_credential_names);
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

    std::variant<std::unique_ptr<SocketIoTransportPort>, StartupError>
    make_stream_transport(const StreamConfig& config, SocketIoOptions options) noexcept override
    {
        auto created = WinWebSocketIoTransport::create(config, options, &sink_);
        if (auto* e = std::get_if<StartupError>(&created)) {
            return *e;
        }
        return std::unique_ptr<SocketIoTransportPort>{
            std::get<std::unique_ptr<WinWebSocketIoTransport>>(std::move(created))};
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
        return live_transport::xts_md_exit_setup_failed;
    }
    ProcessXtsMdEnvironment environment;
    return live_transport::run_xts_md_cli(args, environment);
}
