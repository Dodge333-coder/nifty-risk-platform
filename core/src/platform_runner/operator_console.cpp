// Operator console and console session (TPLAT-064). See
// include/trading_platform/runner/operator_console.hpp for the rules.

#include <trading_platform/adapters/simulated_matcher.hpp>
#include <trading_platform/domain/clock.hpp>
#include <trading_platform/domain/contracts.hpp>
#include <trading_platform/domain/primitives.hpp>
#include <trading_platform/kill_switch/kill_switch.hpp>
#include <trading_platform/runner/operator_console.hpp>
#include <trading_platform/runner/platform_runner.hpp>
#include <trading_platform/sandbox/synthetic_xts_v2.hpp>

#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace trading_platform::kill_switch {

namespace d = domain;

std::optional<std::string> OperatorConsole::status() const noexcept
{
    return runner_->status_report();
}

std::optional<runner::RunnerError> OperatorConsole::emergency_halt(d::OperatorId operator_id,
                                                                   std::string_view reason) noexcept
{
    return runner_->operator_halt(operator_id, reason);
}

std::optional<runner::RunnerError> OperatorConsole::reset_latch(d::OperatorId operator_id,
                                                                std::string_view reason) noexcept
{
    // The only place an OperatorAuthority is created: a valid operator only.
    const std::optional<OperatorAuthority> authority = OperatorAuthority::grant(operator_id);
    if (!authority) {
        return runner::RunnerError::INVALID_OPERATOR;
    }
    if (reason.empty() || reason.size() > max_reason_bytes) {
        return runner::RunnerError::INVALID_REASON;
    }
    return runner_->reset_latch(*authority, reason);
}

std::optional<runner::RunnerError>
OperatorConsole::request_recovery(d::OperatorId operator_id) noexcept
{
    return runner_->operator_recovery(operator_id);
}

std::optional<runner::RunnerError> OperatorConsole::reconcile() noexcept
{
    return runner_->reconcile();
}

std::optional<runner::RunnerError>
OperatorConsole::human_enable(d::OperatorId operator_id, d::GlobalTradingState mode) noexcept
{
    return runner_->human_enable(operator_id, mode);
}

std::optional<runner::RunnerError> OperatorConsole::hard_stop(d::OperatorId operator_id) noexcept
{
    return runner_->hard_stop(operator_id);
}

}  // namespace trading_platform::kill_switch

namespace trading_platform::runner {

namespace d = domain;

namespace {

constexpr std::int64_t nanoseconds_per_millisecond = 1'000'000;

std::vector<std::string_view> split(std::string_view line)
{
    std::vector<std::string_view> tokens;
    std::size_t pos = 0;
    while (pos < line.size()) {
        while (pos < line.size() && (line[pos] == ' ' || line[pos] == '\t')) {
            ++pos;
        }
        const std::size_t begin = pos;
        while (pos < line.size() && line[pos] != ' ' && line[pos] != '\t') {
            ++pos;
        }
        if (pos > begin) {
            tokens.push_back(line.substr(begin, pos - begin));
        }
    }
    return tokens;
}

// A decimal number without sign, at most 18 digits; nullopt otherwise.
std::optional<std::uint64_t> parse_u64(std::string_view text) noexcept
{
    if (text.empty() || text.size() > 18) {
        return std::nullopt;
    }
    std::uint64_t value = 0;
    for (const char c : text) {
        if (c < '0' || c > '9') {
            return std::nullopt;
        }
        value = value * 10u + static_cast<std::uint64_t>(c - '0');
    }
    return value;
}

std::optional<std::int64_t> parse_i64(std::string_view text) noexcept
{
    const auto v = parse_u64(text);
    if (!v) {
        return std::nullopt;
    }
    return static_cast<std::int64_t>(*v);
}

std::optional<d::MarketEventType> parse_event_type(std::string_view text) noexcept
{
    if (text == "TRADE") {
        return d::MarketEventType::TRADE;
    }
    if (text == "BEST_BID") {
        return d::MarketEventType::BEST_BID;
    }
    if (text == "BEST_ASK") {
        return d::MarketEventType::BEST_ASK;
    }
    return std::nullopt;
}

std::optional<d::GlobalTradingState> parse_mode(std::string_view text) noexcept
{
    for (const d::GlobalTradingState s : d::all_global_trading_states) {
        if (d::to_string(s) == text) {
            return s;
        }
    }
    return std::nullopt;
}

// The words of a reason, joined by single spaces.
std::string join(const std::vector<std::string_view>& tokens, std::size_t from)
{
    std::string out;
    for (std::size_t i = from; i < tokens.size(); ++i) {
        if (!out.empty()) {
            out += ' ';
        }
        out += tokens[i];
    }
    return out;
}

}  // namespace

std::string ConsoleSession::execute(std::string_view line) noexcept
{
    try {
        while (!line.empty() &&
               (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) {
            line.remove_suffix(1);
        }
        std::size_t first = 0;
        while (first < line.size() && (line[first] == ' ' || line[first] == '\t')) {
            ++first;
        }
        line.remove_prefix(first);
        if (line.empty() || line.front() == '#') {
            return {};
        }
        ++commands_;
        std::string out = "> ";
        out += line;
        out += '\n';
        out += dispatch(line);
        return out;
    } catch (...) {
        ++errors_;
        return "error RESOURCE_EXHAUSTED\n";
    }
}

std::string ConsoleSession::run_script(std::string_view script) noexcept
{
    try {
        std::string out;
        std::size_t pos = 0;
        while (pos <= script.size() && !finished_) {
            const std::size_t end = script.find('\n', pos);
            const std::size_t stop = end == std::string_view::npos ? script.size() : end;
            out += execute(script.substr(pos, stop - pos));
            if (end == std::string_view::npos) {
                break;
            }
            pos = end + 1;
        }
        return out;
    } catch (...) {
        ++errors_;
        return "error RESOURCE_EXHAUSTED\n";
    }
}

std::string ConsoleSession::dispatch(std::string_view line)
{
    const std::vector<std::string_view> t = split(line);
    const std::string_view cmd = t.front();
    std::optional<RunnerError> result;
    bool parsed = true;

    const auto operator_at = [&](std::size_t i) -> std::optional<d::OperatorId> {
        if (t.size() <= i) {
            return std::nullopt;
        }
        const auto v = parse_u64(t[i]);
        return v ? std::optional<d::OperatorId>{d::OperatorId{*v}} : std::nullopt;
    };

    if (cmd == "quit" && t.size() == 1) {
        finished_ = true;
        return "ok quit\n";
    }
    if (cmd == "status" && t.size() == 1) {
        const std::optional<std::string> report = console_->status();
        if (!report) {
            ++errors_;
            return "error RESOURCE_EXHAUSTED\n";
        }
        return *report;
    }
    if (cmd == "advance" && t.size() == 2) {
        const auto ms = parse_i64(t[1]);
        if (!ms || *ms > std::numeric_limits<std::int64_t>::max() / nanoseconds_per_millisecond ||
            !clock_->advance(d::Duration{*ms * nanoseconds_per_millisecond})) {
            ++errors_;
            return "error INVALID_ARGUMENT\n";
        }
        return "ok now=" + std::to_string(clock_->peek().nanoseconds_since_epoch()) + "\n";
    }
    if (cmd == "start" && t.size() == 1) {
        result = runner_->start();
    } else if (cmd == "heartbeat" && t.size() == 1) {
        result = runner_->heartbeat();
    } else if (cmd == "reconcile" && t.size() == 1) {
        result = console_->reconcile();
    } else if (cmd == "disconnect" && t.size() == 1) {
        result = runner_->venue_disconnected();
    } else if (cmd == "reconnect" && t.size() == 1) {
        result = runner_->venue_reconnected();
    } else if (cmd == "tick" && t.size() == 5) {
        const auto instrument = parse_u64(t[1]);
        const auto type = parse_event_type(t[2]);
        const auto price = d::Price::parse(t[3]);
        const auto size = parse_i64(t[4]);
        if (!instrument || !type || !price || !size || !next_event_) {
            parsed = false;
        } else {
            const d::Timestamp now = clock_->peek();
            const std::uint64_t id = *next_event_;
            next_event_ = id == std::numeric_limits<std::uint64_t>::max()
                              ? std::nullopt
                              : std::optional<std::uint64_t>{id + 1u};
            const std::uint64_t sequence = ++feed_sequence_[*instrument];
            const auto header =
                d::ContractHeader::create(d::ContractId{id}, feed_, d::SequenceNumber{id}, now);
            if (!header.has_value()) {
                parsed = false;
            } else {
                const auto event = d::MarketEvent::create(
                    header.value(), d::InstrumentId{*instrument}, *type, *price, d::Quantity{*size},
                    now, now, d::SequenceNumber{sequence});
                if (!event.has_value()) {
                    parsed = false;
                } else {
                    result = runner_->on_market_event(event.value());
                }
            }
        }
    } else if (cmd == "venue" && t.size() >= 3) {
        const auto id = parse_u64(t[1]);
        sandbox::XtsOrderScript script;
        if (t[2] == "ACK" && t.size() == 3) {
            script.on_submit.push_back(
                adapters::ScriptedEvent::signal(d::Duration{0}, d::OrderEventType::ACK));
        } else if (t[2] == "REJECT" && t.size() == 3) {
            script.on_submit.push_back(
                adapters::ScriptedEvent::signal(d::Duration{0}, d::OrderEventType::REJECT));
        } else if (t[2] == "FILL" && t.size() == 5) {
            const auto quantity = parse_i64(t[3]);
            const auto price = d::Price::parse(t[4]);
            if (!quantity || !price) {
                parsed = false;
            } else {
                script.on_submit.push_back(
                    adapters::ScriptedEvent::signal(d::Duration{0}, d::OrderEventType::ACK));
                script.on_submit.push_back(adapters::ScriptedEvent::fill(
                    d::Duration{0}, d::OrderEventType::FULL_FILL, d::Quantity{*quantity}, *price));
            }
        } else {
            parsed = false;
        }
        if (parsed && id) {
            result = runner_->script_venue_order(d::OrderId{*id}, std::move(script));
        } else {
            parsed = false;
        }
    } else if (cmd == "intent" && (t.size() == 6 || t.size() == 7)) {
        const auto instrument = parse_u64(t[1]);
        const auto strategy = parse_u64(t[2]);
        const auto quantity = parse_i64(t[4]);
        const bool buy = t[3] == "BUY";
        const bool sell = t[3] == "SELL";
        std::optional<d::Price> limit;
        bool market = false;
        if (t[5] == "LIMIT" && t.size() == 7) {
            limit = d::Price::parse(t[6]);
        } else if (t[5] == "MARKET" && t.size() == 6) {
            market = true;
        }
        if (!instrument || !strategy || !quantity || !(buy || sell) || !(market || limit)) {
            parsed = false;
        } else {
            const IntentProposal proposal{d::StrategyId{*strategy},
                                          buy ? d::Side::BUY : d::Side::SELL,
                                          d::Quantity{*quantity},
                                          market ? d::OrderType::MARKET : d::OrderType::LIMIT,
                                          limit,
                                          d::TimeInForce::DAY};
            result = runner_->evaluate_intent(d::InstrumentId{*instrument}, proposal);
        }
    } else if ((cmd == "halt" || cmd == "reset") && t.size() >= 3) {
        const auto op = operator_at(1);
        const std::string reason = join(t, 2);
        if (!op) {
            parsed = false;
        } else {
            result = cmd == "halt" ? console_->emergency_halt(*op, reason)
                                   : console_->reset_latch(*op, reason);
        }
    } else if (cmd == "recover" && t.size() == 2) {
        const auto op = operator_at(1);
        if (!op) {
            parsed = false;
        } else {
            result = console_->request_recovery(*op);
        }
    } else if (cmd == "enable" && t.size() == 3) {
        const auto op = operator_at(1);
        const auto mode = parse_mode(t[2]);
        if (!op || !mode) {
            parsed = false;
        } else {
            result = console_->human_enable(*op, *mode);
        }
    } else if (cmd == "stop" && t.size() == 2) {
        const auto op = operator_at(1);
        if (!op) {
            parsed = false;
        } else {
            result = console_->hard_stop(*op);
        }
    } else {
        parsed = false;
    }

    if (!parsed) {
        ++errors_;
        return "error INVALID_COMMAND\n";
    }
    std::string out;
    if (result) {
        ++errors_;
        out = "error ";
        out += to_string(*result);
    } else {
        out = "ok";
    }
    out += " state=";
    out += d::to_string(runner_->trading_state());
    out += " latch=";
    out += runner_->kill_switch_active() ? "SET" : "CLEAR";
    out += '\n';
    return out;
}

}  // namespace trading_platform::runner
