// trading_platform_runner: the offline console binary (TPLAT-064; Gate 0
// rulings C4 and C6). The composition root's I/O edge: it reads the risk
// config, its approval record, and an optional script from files, reads
// commands from standard input in the interactive mode, writes the transcript
// to standard output, and keeps the journal in a file (--journal) or in
// memory. Everything else is injected into runner::PlatformRunner.
//
//   trading_platform_runner --risk-config <file> --approval <file>
//                           --start-ns <ns since epoch> [--script <file>]
//                           [--journal <file>]
//
// Offline only (ADR-0004 E3-E5; TPLAT-044: live trading is NO-GO):
//   - Time is a ManualClock that starts at --start-ns and moves only by the
//     `advance` command: no ambient time, no SystemClock.
//   - Market data comes from adapter_recorded_market_data, fed by `tick`
//     commands. No feed connection exists.
//   - The XTS translation round trips of SELF_TEST use in-process loopback
//     transports that answer from the translator's own UNCONFIRMED wire
//     hypotheses (adapters::xts_wire). They open nothing; every base URI and
//     path is an RFC 2606 reserved placeholder, and every credential is a
//     placeholder that reaches nothing.
//   - The PAPER venue is the synthetic XTS v2 sandbox; SHADOW has no venue.
//   - No network library is linked (scripts/check_dependency_direction.py).
//
// The approval file has one "key = value" per line: config_version, checksum
// (64 lowercase hex digits), change_record_id, author, approver, and
// approved_at_ns. Exit status: 0 when the session ran, 2 on a usage or file
// error, 3 when the composition could not be built.

#include <trading_platform/adapters/file_journal.hpp>
#include <trading_platform/adapters/http_transport_port.hpp>
#include <trading_platform/adapters/recorded_market_data.hpp>
#include <trading_platform/adapters/socketio_transport_port.hpp>
#include <trading_platform/adapters/xts_rest_translator.hpp>
#include <trading_platform/adapters/xts_socketio_translator.hpp>
#include <trading_platform/audit/journal.hpp>
#include <trading_platform/audit/memory_journal.hpp>
#include <trading_platform/domain/clock.hpp>
#include <trading_platform/domain/primitives.hpp>
#include <trading_platform/rms/config_loader.hpp>
#include <trading_platform/runner/operator_console.hpp>
#include <trading_platform/runner/platform_runner.hpp>

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace {

namespace ad = trading_platform::adapters;
namespace au = trading_platform::audit;
namespace d = trading_platform::domain;
namespace ks = trading_platform::kill_switch;
namespace r = trading_platform::rms;
namespace rn = trading_platform::runner;

constexpr std::int64_t millisecond = 1'000'000;
constexpr std::int64_t second = 1'000 * millisecond;

// ---------------------------------------------------------------------------
// Loopback transports (in-process; nothing leaves the process)
// ---------------------------------------------------------------------------

std::string quoted(std::string_view text)
{
    std::string out = "\"";
    out += text;
    out += "\"";
    return out;
}

// A success envelope around `result` (adapters::xts_wire, UNCONFIRMED).
std::string success_envelope(const std::string& result)
{
    namespace w = ad::xts_wire;
    return "{" + quoted(w::envelope_type) + ":" + quoted(w::envelope_success) + "," +
           quoted(w::envelope_result) + ":" + result + "}";
}

// Answers the login with a placeholder session token and the order book with
// an empty book; refuses everything else before sending (NOT_SENT).
class LoopbackHttpTransport final : public ad::HttpTransportPort {
  public:
    [[nodiscard]] ad::HttpResult send(const ad::HttpRequest& request) noexcept override
    {
        try {
            ++requests_;
            if (request.operation == ad::xts_operation::session) {
                return ad::HttpResponse{ad::http_status_success,
                                        {},
                                        success_envelope("{" + quoted(ad::xts_wire::token) + ":" +
                                                         quoted("<offline-loopback-session>") +
                                                         "}")};
            }
            if (request.operation == ad::xts_operation::order_book) {
                return ad::HttpResponse{ad::http_status_success, {}, success_envelope("[]")};
            }
            return ad::TransportFailure::NOT_SENT;
        } catch (...) {
            return ad::TransportFailure::NOT_SENT;
        }
    }

    std::uint64_t requests() const noexcept { return requests_; }

  private:
    std::uint64_t requests_ = 0;
};

// Opens at once and reports one CONNECTED frame.
class LoopbackStreamTransport final : public ad::SocketIoTransportPort {
  public:
    [[nodiscard]] ad::SocketIoOpenStatus open(const ad::SocketIoSubscription&) noexcept override
    {
        pending_ = true;
        return ad::SocketIoOpenStatus::STARTED;
    }

    [[nodiscard]] std::optional<ad::SocketIoFrame> poll() noexcept override
    {
        if (!pending_) {
            return std::nullopt;
        }
        pending_ = false;
        return ad::SocketIoFrame{ad::SocketIoFrameKind::CONNECTED, {}, {}};
    }

    void close() noexcept override { pending_ = false; }

  private:
    bool pending_ = false;
};

// Emergency records (the journal could not take them) go to standard error.
class StandardErrorSink final : public ks::SecondarySink {
  public:
    void record_emergency(const ks::EmergencyRecord& record) noexcept override
    {
        std::fprintf(stderr, "EMERGENCY record type=%u at=%lld\n",
                     static_cast<unsigned>(record.type),
                     static_cast<long long>(record.at.nanoseconds_since_epoch()));
    }
};

// ---------------------------------------------------------------------------
// Files and arguments
// ---------------------------------------------------------------------------

std::optional<std::string> read_file(const std::filesystem::path& path)
{
    std::ifstream in{path, std::ios::binary};
    if (!in) {
        return std::nullopt;
    }
    std::ostringstream text;
    text << in.rdbuf();
    return text.str();
}

std::string trim(std::string_view s)
{
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) {
        s.remove_prefix(1);
    }
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) {
        s.remove_suffix(1);
    }
    return std::string{s};
}

std::optional<std::int64_t> parse_ns(std::string_view text)
{
    if (text.empty() || text.size() > 19) {
        return std::nullopt;
    }
    std::int64_t v = 0;
    for (const char c : text) {
        if (c < '0' || c > '9') {
            return std::nullopt;
        }
        v = v * 10 + (c - '0');
    }
    return v;
}

std::optional<d::Sha256Digest> parse_digest(std::string_view hex)
{
    if (hex.size() != 64) {
        return std::nullopt;
    }
    d::Sha256Digest::Bytes bytes{};
    for (std::size_t i = 0; i < 32; ++i) {
        unsigned value = 0;
        for (std::size_t k = 0; k < 2; ++k) {
            const char c = hex[2 * i + k];
            unsigned nibble = 0;
            if (c >= '0' && c <= '9') {
                nibble = static_cast<unsigned>(c - '0');
            } else if (c >= 'a' && c <= 'f') {
                nibble = static_cast<unsigned>(c - 'a' + 10);
            } else {
                return std::nullopt;
            }
            value = value * 16u + nibble;
        }
        bytes[i] = static_cast<std::uint8_t>(value);
    }
    return d::Sha256Digest{bytes};
}

std::optional<r::ConfigApprovalRecord> parse_approval(std::string_view text)
{
    std::map<std::string, std::string> fields;
    std::istringstream lines{std::string{text}};
    std::string line;
    while (std::getline(lines, line)) {
        const std::string clean = trim(line);
        if (clean.empty() || clean.front() == '#') {
            continue;
        }
        const std::size_t eq = clean.find('=');
        if (eq == std::string::npos) {
            return std::nullopt;
        }
        if (!fields.emplace(trim(clean.substr(0, eq)), trim(clean.substr(eq + 1))).second) {
            return std::nullopt;
        }
    }
    const auto field = [&](const char* name) -> std::optional<std::string> {
        const auto it = fields.find(name);
        return it == fields.end() ? std::nullopt : std::optional<std::string>{it->second};
    };
    const auto version = field("config_version");
    const auto checksum = field("checksum");
    const auto change = field("change_record_id");
    const auto author = field("author");
    const auto approver = field("approver");
    const auto approved_at = field("approved_at_ns");
    if (fields.size() != 6 || !version || !checksum || !change || !author || !approver ||
        !approved_at) {
        return std::nullopt;
    }
    const auto v = d::ConfigVersion::create(*version);
    const auto c = parse_digest(*checksum);
    const auto cr = r::ChangeRecordId::create(*change);
    const auto a = r::ApprovalIdentity::create(*author);
    const auto b = r::ApprovalIdentity::create(*approver);
    const auto at = parse_ns(*approved_at);
    if (!v || !c || !cr || !a || !b || !at) {
        return std::nullopt;
    }
    return r::ConfigApprovalRecord{*v, *c, *cr, *a, *b, d::Timestamp{*at}};
}

int usage()
{
    std::fprintf(stderr,
                 "usage: trading_platform_runner --risk-config <file> --approval <file>\n"
                 "       --start-ns <ns since epoch> [--script <file>] [--journal <file>]\n");
    return 2;
}

// ---------------------------------------------------------------------------
// The offline composition (synthetic placeholder values; none confirmed)
// ---------------------------------------------------------------------------

std::optional<rn::RunnerConfig> offline_config(std::string risk_text,
                                               const r::ConfigApprovalRecord& approval)
{
    // The instruments are the risk config's allowed instruments.
    const auto parsed = r::parse_risk_config(risk_text, approval);
    if (!parsed.has_value() || !parsed.value().config.allowed_instruments) {
        return std::nullopt;
    }
    const std::vector<d::InstrumentId> instruments = *parsed.value().config.allowed_instruments;

    ad::XtsRestConfig rest;
    rest.base_uri = "https://loopback.invalid";
    rest.session_path = "/offline-session";
    rest.place_order_path = "/offline-place";
    rest.cancel_order_path = "/offline-cancel";
    rest.order_book_path = "/offline-book";
    rest.session_source = "SRC_OFFLINE";
    rest.exchange_segment = "SEG_OFFLINE";
    rest.product_type = "PROD_OFFLINE";
    rest.order_identifier_prefix = "TP";
    rest.order_identifier_max_length = 30;
    for (const d::InstrumentId instrument : instruments) {
        rest.instruments.push_back(
            ad::XtsInstrumentMapping{instrument, 900'000 + instrument.value()});
    }
    rest.max_body_bytes = 64 * 1024;

    const auto app_key = ad::XtsAppKey::create("<offline-loopback-app>");
    const auto app_pass = ad::XtsSecretKey::create("<offline-loopback-pass>");
    const auto stream_token = ad::XtsSocketIoSessionToken::create("<offline-loopback-stream>");
    if (!app_key || !app_pass || !stream_token) {
        return std::nullopt;
    }

    const trading_platform::orchestration::OrchestrationConfig windows{
        *d::ConfigVersion::create("ORCH-OFFLINE-1"),
        d::Duration{5 * second},
        d::Duration{5 * second},
        d::Duration{2 * second},
        d::Duration{3 * second},
        d::Duration{1 * second},
        3u,
        64u,
    };
    const d::ConfigRecord windows_approval{
        windows.version, trading_platform::orchestration::config_checksum(windows)};
    const auto observability = trading_platform::observability::ObservabilityConfig::create(
        d::Duration{30 * second}, d::Duration{90 * second});
    if (!observability) {
        return std::nullopt;
    }
    return rn::RunnerConfig{
        instruments,
        std::move(risk_text),
        approval,
        r::MarginView{*d::Money::parse("1000000"), *d::Money::parse("100")},
        d::Duration{120 * second},
        d::Duration{3'600 * second},
        trading_platform::reconciliation::ReconciliationPolicy{d::Duration{5 * second}},
        *observability,
        windows,
        windows_approval,
        trading_platform::sandbox::XtsFixture{
            d::Duration{0}, trading_platform::sandbox::RateLimitMode::NONE, 0u, d::Duration{0},
            trading_platform::sandbox::FillIdMode::PER_FILL,
            trading_platform::sandbox::QueryMode::AUTHORITATIVE, d::Duration{0},
            trading_platform::sandbox::CancelMode::CONFIRM},
        rn::TranslationProbe{rest, *app_key, *app_pass,
                             ad::XtsSocketIoConfig{"/offline-interactive", "offline-order-event",
                                                   "offline-trade-event", "TP", d::ProducerId{60},
                                                   d::SequenceNumber{1}, d::Duration{30 * second},
                                                   64 * 1024, d::Duration{19'800 * second}},
                             *stream_token, 8u},
        rn::RunnerIdentity{
            d::ProducerId{51},
            d::ProducerId{52},
            d::ProducerId{53},
            d::ProducerId{51},
            d::ContractId{500'000},
            d::IntentId{1},
            d::KillSwitchEpoch{1},
            r::EngineIdentity{d::ProducerId{54}, d::ContractId{1'000'000}, d::SequenceNumber{1},
                              d::RiskDecisionId{70'000}, d::OrderId{90'000}},
            trading_platform::reconciliation::EngineIdentity{
                d::ProducerId{55}, d::ContractId{2'000'000}, d::SequenceNumber{1}},
            ad::SimulatedMatcherIdentity{d::ProducerId{56}, d::ContractId{3'000'000},
                                         d::SequenceNumber{1}},
        },
    };
}

}  // namespace

int main(int argc, char** argv)
{
    std::map<std::string, std::string> args;
    for (int i = 1; i + 1 < argc; i += 2) {
        if (!args.emplace(argv[i], argv[i + 1]).second) {
            return usage();
        }
    }
    if ((argc - 1) % 2 != 0 || !args.count("--risk-config") || !args.count("--approval") ||
        !args.count("--start-ns")) {
        return usage();
    }
    for (const auto& [key, value] : args) {
        if (key != "--risk-config" && key != "--approval" && key != "--start-ns" &&
            key != "--script" && key != "--journal") {
            return usage();
        }
    }
    const auto risk_text = read_file(args.at("--risk-config"));
    const auto approval_text = read_file(args.at("--approval"));
    const auto start_ns = parse_ns(args.at("--start-ns"));
    std::optional<std::string> script;
    if (args.count("--script")) {
        script = read_file(args.at("--script"));
        if (!script) {
            std::fprintf(stderr, "error: cannot read the script\n");
            return 2;
        }
    }
    if (!risk_text || !approval_text || !start_ns) {
        std::fprintf(stderr, "error: cannot read the risk config, the approval, or --start-ns\n");
        return 2;
    }
    const auto approval = parse_approval(*approval_text);
    if (!approval) {
        std::fprintf(stderr, "error: the approval file is not well formed\n");
        return 2;
    }
    auto config = offline_config(*risk_text, *approval);
    if (!config) {
        std::fprintf(stderr, "error: the offline composition could not be built\n");
        return 3;
    }

    d::ManualClock clock{d::Timestamp{*start_ns}};
    au::MemoryJournal memory_journal;
    std::optional<ad::FileJournal> file_journal;
    au::JournalWriter* journal = &memory_journal;
    if (args.count("--journal")) {
        auto opened = ad::FileJournal::open(args.at("--journal"));
        if (!opened.has_value()) {
            std::fprintf(stderr, "error: the journal file could not be opened\n");
            return 2;
        }
        file_journal.emplace(std::move(opened.value()));
        journal = &*file_journal;
    }
    auto market = ad::RecordedMarketDataAdapter::create(
        clock,
        ad::RecordedMarketDataIdentity{d::ProducerId{57}, d::ContractId{4'000'000},
                                       d::SequenceNumber{1}},
        config->stale_halt_age);
    if (!market) {
        return 3;
    }
    LoopbackHttpTransport rest_transport;
    LoopbackStreamTransport stream_transport;
    StandardErrorSink secondary;

    auto runner = std::make_unique<rn::PlatformRunner>(std::move(*config), *journal, clock, *market,
                                                       secondary, rest_transport, stream_transport);
    ks::OperatorConsole console{*runner};
    rn::ConsoleSession session{*runner, console, clock,
                               rn::SessionIdentity{d::ProducerId{58}, d::ContractId{5'000'000}}};

    std::cout << "# trading_platform_runner (TPLAT-064): offline only; LIVE is NO-GO\n";
    if (script) {
        std::cout << session.run_script(*script);
    } else {
        std::string line;
        while (!session.finished() && std::getline(std::cin, line)) {
            std::cout << session.execute(line) << std::flush;
        }
    }
    std::cout << "# commands " << session.commands() << " errors " << session.errors() << "\n";
    return 0;
}
