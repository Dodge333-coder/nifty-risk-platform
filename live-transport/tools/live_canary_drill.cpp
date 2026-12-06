// live_canary_drill: the 1-lot options canary drill binary (LIVE-TR-004).
//
// Wires the process environment, the WinHTTP REST transport, the wall clock
// (for the order tag only), and the standard streams into run_canary_cli()
// (include/live_transport/canary_drill.hpp), which holds all of the logic and
// is covered by the offline tests. Without --execute-canary, --auth-id, and
// order parameters inside the binding envelope the drill prints its refusal
// and exits with code 2 before reading any credential or creating any
// transport.
//
// Running it against a real endpoint is not authorized by LIVE-TR-004: it
// needs every precondition of TPLAT-044 section 9.4 and the TPLAT-065 run
// gate.

#include <live_transport/canary_drill.hpp>
#include <live_transport/crash_policy.hpp>
#include <live_transport/win_http_rest_transport.hpp>

#include <chrono>
#include <cstdio>
#include <string_view>
#include <vector>

namespace {

using live_transport::DrillClock;
using live_transport::DrillCredentialFailure;
using live_transport::DrillRestCredentials;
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

class ProcessCanaryEnvironment final : public live_transport::CanaryEnvironment {
  public:
    const live_transport::ConfigSource& configuration() noexcept override { return environment_; }

    std::variant<DrillRestCredentials, DrillCredentialFailure>
    take_rest_credentials() noexcept override
    {
        return live_transport::take_drill_rest_credentials(live_transport::canary_credential_names);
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
        return live_transport::canary_exit_setup_failed;
    }
    ProcessCanaryEnvironment environment;
    return live_transport::run_canary_cli(args, environment);
}
