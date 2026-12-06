// Kill switch (TPLAT-040). See
// include/trading_platform/kill_switch/kill_switch.hpp for the rules.

#include <trading_platform/audit/journal.hpp>
#include <trading_platform/domain/clock.hpp>
#include <trading_platform/domain/contracts.hpp>
#include <trading_platform/domain/primitives.hpp>
#include <trading_platform/domain/trading_state_machine.hpp>
#include <trading_platform/execution/execution_port.hpp>
#include <trading_platform/kill_switch/kill_switch.hpp>

#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace trading_platform::kill_switch {

namespace d = domain;

namespace {

// ---------------------------------------------------------------------------
// Enumeration checks
// ---------------------------------------------------------------------------

bool is_defined(d::FailClosedCause v) noexcept
{
    for (const d::FailClosedCause c : d::all_fail_closed_causes) {
        if (c == v) {
            return true;
        }
    }
    return false;
}

bool is_defined(d::GlobalTradingState v) noexcept
{
    for (const d::GlobalTradingState s : d::all_global_trading_states) {
        if (s == v) {
            return true;
        }
    }
    return false;
}

bool is_defined(d::TradingEvent v) noexcept
{
    for (const d::TradingEvent e : d::all_trading_events) {
        if (e == v) {
            return true;
        }
    }
    return false;
}

bool is_defined(d::TradingTransitionOutcome v) noexcept
{
    return d::to_string(v) != "INVALID_OUTCOME";
}

bool is_defined(d::TradingInvalidReason v) noexcept { return d::to_string(v) != "INVALID_REASON"; }

bool is_defined(KillSwitchAction v) noexcept { return to_string(v) != "INVALID"; }

bool is_defined(ActivationSource v) noexcept { return to_string(v) != "INVALID"; }

bool is_defined(SendRefusal v) noexcept { return to_string(v) != "INVALID"; }

// The rules shared by encode_blocked_send() and decode_blocked_send().
bool is_consistent(const BlockedSendRecord& r) noexcept
{
    return is_defined(r.refusal) && r.client_order_id.is_valid() && r.decision_id.is_valid() &&
           r.intent_id.is_valid() && r.request_epoch.is_valid() && r.current_epoch.is_valid() &&
           (r.refusal != SendRefusal::EPOCH_MISMATCH || r.request_epoch != r.current_epoch);
}

std::uint32_t saturate_u32(std::size_t n) noexcept
{
    return n > std::numeric_limits<std::uint32_t>::max() ? std::numeric_limits<std::uint32_t>::max()
                                                         : static_cast<std::uint32_t>(n);
}

// ---------------------------------------------------------------------------
// Encoding helpers
// ---------------------------------------------------------------------------

void put_u8(std::vector<std::uint8_t>& out, std::uint8_t v) { out.push_back(v); }

void put_u32(std::vector<std::uint8_t>& out, std::uint32_t v)
{
    for (int i = 0; i < 4; ++i) {
        out.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
    }
}

void put_u64(std::vector<std::uint8_t>& out, std::uint64_t v)
{
    for (int i = 0; i < 8; ++i) {
        out.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
    }
}

void put_i64(std::vector<std::uint8_t>& out, std::int64_t v)
{
    // Two's-complement bit pattern (modular conversion, well defined in C++20).
    put_u64(out, static_cast<std::uint64_t>(v));
}

void put_flag(std::vector<std::uint8_t>& out, bool v) { out.push_back(v ? 1u : 0u); }

// Reads fixed-width little-endian fields; any read past the end fails, and
// the reader stays failed.
class Reader {
  public:
    explicit Reader(std::span<const std::uint8_t> bytes) noexcept : bytes_{bytes} {}

    bool ok() const noexcept { return ok_; }
    bool at_end() const noexcept { return pos_ == bytes_.size(); }

    std::uint8_t u8() noexcept
    {
        if (!ok_ || pos_ >= bytes_.size()) {
            ok_ = false;
            return 0;
        }
        return bytes_[pos_++];
    }

    std::uint32_t u32() noexcept
    {
        std::uint32_t v = 0;
        for (int i = 0; i < 4; ++i) {
            v |= static_cast<std::uint32_t>(u8()) << (8 * i);
        }
        return v;
    }

    std::uint64_t u64() noexcept
    {
        std::uint64_t v = 0;
        for (int i = 0; i < 8; ++i) {
            v |= static_cast<std::uint64_t>(u8()) << (8 * i);
        }
        return v;
    }

    std::int64_t i64() noexcept { return static_cast<std::int64_t>(u64()); }

    // A 0/1 flag; any other value fails the reader.
    bool flag() noexcept
    {
        const std::uint8_t v = u8();
        if (v > 1u) {
            ok_ = false;
        }
        return v == 1u;
    }

    std::span<const std::uint8_t> take(std::size_t n) noexcept
    {
        if (!ok_ || bytes_.size() - pos_ < n) {
            ok_ = false;
            return {};
        }
        const auto out = bytes_.subspan(pos_, n);
        pos_ += n;
        return out;
    }

  private:
    std::span<const std::uint8_t> bytes_;
    std::size_t pos_ = 0;
    bool ok_ = true;
};

}  // namespace

// ---------------------------------------------------------------------------
// Kill-switch record payload
// ---------------------------------------------------------------------------

std::optional<std::vector<std::uint8_t>> encode_kill_switch_record(const KillSwitchRecord& record)
{
    if (!is_defined(record.action) || !is_defined(record.source) || !is_defined(record.cause) ||
        !is_defined(record.state_before) || !is_defined(record.state_after) ||
        (record.operator_id && !record.operator_id->is_valid()) ||
        record.reason.size() > max_reason_bytes) {
        return std::nullopt;
    }
    std::vector<std::uint8_t> out;
    out.reserve(36 + record.reason.size());
    put_u8(out, kill_switch_record_format_version);
    put_u8(out, static_cast<std::uint8_t>(record.action));
    put_u8(out, static_cast<std::uint8_t>(record.source));
    put_u8(out, static_cast<std::uint8_t>(record.cause));
    put_flag(out, record.operator_id.has_value());
    put_u64(out, record.operator_id ? record.operator_id->value() : 0u);
    put_i64(out, record.at.nanoseconds_since_epoch());
    put_u8(out, static_cast<std::uint8_t>(record.state_before));
    put_u8(out, static_cast<std::uint8_t>(record.state_after));
    put_u32(out, record.working_orders);
    put_u32(out, record.cancels_sent);
    put_u32(out, record.cancels_failed);
    put_u8(out, static_cast<std::uint8_t>(record.reason.size()));
    for (const char c : record.reason) {
        out.push_back(static_cast<std::uint8_t>(c));
    }
    return out;
}

std::optional<KillSwitchRecord> decode_kill_switch_record(std::span<const std::uint8_t> payload)
{
    Reader in{payload};
    if (in.u8() != kill_switch_record_format_version) {
        return std::nullopt;
    }
    const auto action = static_cast<KillSwitchAction>(in.u8());
    const auto source = static_cast<ActivationSource>(in.u8());
    const auto cause = static_cast<d::FailClosedCause>(in.u8());
    const bool has_operator = in.flag();
    const std::uint64_t operator_value = in.u64();
    const d::Timestamp at{in.i64()};
    const auto before = static_cast<d::GlobalTradingState>(in.u8());
    const auto after = static_cast<d::GlobalTradingState>(in.u8());
    const std::uint32_t working = in.u32();
    const std::uint32_t sent = in.u32();
    const std::uint32_t failed = in.u32();
    const std::uint8_t reason_length = in.u8();
    const auto reason_bytes = in.take(reason_length);
    if (!in.ok() || !in.at_end() || !is_defined(action) || !is_defined(source) ||
        !is_defined(cause) || !is_defined(before) || !is_defined(after) ||
        (has_operator && operator_value == 0u) || (!has_operator && operator_value != 0u)) {
        return std::nullopt;
    }
    std::string reason;
    reason.reserve(reason_bytes.size());
    for (const std::uint8_t b : reason_bytes) {
        reason.push_back(static_cast<char>(b));
    }
    std::optional<d::OperatorId> operator_id;
    if (has_operator) {
        operator_id = d::OperatorId{operator_value};
    }
    return KillSwitchRecord{action,  source, cause,  operator_id,      at, before, after,
                            working, sent,   failed, std::move(reason)};
}

// ---------------------------------------------------------------------------
// Blocked-send payload (TPLAT-052)
// ---------------------------------------------------------------------------

std::optional<std::vector<std::uint8_t>> encode_blocked_send(const BlockedSendRecord& record)
{
    if (!is_consistent(record)) {
        return std::nullopt;
    }
    std::vector<std::uint8_t> out;
    out.reserve(blocked_send_payload_bytes);
    put_u8(out, blocked_send_format_version);
    put_u8(out, static_cast<std::uint8_t>(record.refusal));
    put_u64(out, record.client_order_id.value());
    put_u64(out, record.decision_id.value());
    put_u64(out, record.intent_id.value());
    put_u64(out, record.request_epoch.value());
    put_u64(out, record.current_epoch.value());
    put_i64(out, record.at.nanoseconds_since_epoch());
    return out;
}

std::optional<BlockedSendRecord> decode_blocked_send(std::span<const std::uint8_t> payload) noexcept
{
    Reader in{payload};
    if (in.u8() != blocked_send_format_version) {
        return std::nullopt;
    }
    const auto refusal = static_cast<SendRefusal>(in.u8());
    const d::OrderId client_order_id{in.u64()};
    const d::RiskDecisionId decision_id{in.u64()};
    const d::IntentId intent_id{in.u64()};
    const d::KillSwitchEpoch request_epoch{in.u64()};
    const d::KillSwitchEpoch current_epoch{in.u64()};
    const d::Timestamp at{in.i64()};
    const BlockedSendRecord record{refusal,       client_order_id, decision_id, intent_id,
                                   request_epoch, current_epoch,   at};
    if (!in.ok() || !in.at_end() || !is_consistent(record)) {
        return std::nullopt;
    }
    return record;
}

// ---------------------------------------------------------------------------
// Trading transition payload
// ---------------------------------------------------------------------------

std::optional<std::vector<std::uint8_t>>
encode_trading_transition(const d::TradingTransition& transition)
{
    const d::TradingInput& input = transition.input;
    if (!is_defined(transition.from) || !is_defined(transition.to) || !is_defined(input.event) ||
        (input.requested_mode && !is_defined(*input.requested_mode)) ||
        (input.cause && !is_defined(*input.cause)) || !is_defined(transition.outcome) ||
        (transition.invalid_reason && !is_defined(*transition.invalid_reason))) {
        return std::nullopt;
    }
    std::vector<std::uint8_t> out;
    out.reserve(trading_transition_payload_bytes);
    put_u8(out, trading_transition_format_version);
    put_u8(out, static_cast<std::uint8_t>(transition.from));
    put_u8(out, static_cast<std::uint8_t>(transition.to));
    put_u8(out, static_cast<std::uint8_t>(input.event));
    put_i64(out, input.at.nanoseconds_since_epoch());
    // The input is recorded as applied, so a present zero operator ID (a
    // malformed input) is kept.
    put_flag(out, input.operator_id.has_value());
    put_u64(out, input.operator_id ? input.operator_id->value() : 0u);
    put_flag(out, input.requested_mode.has_value());
    put_u8(out, input.requested_mode ? static_cast<std::uint8_t>(*input.requested_mode) : 0u);
    put_flag(out, input.cause.has_value());
    put_u8(out, input.cause ? static_cast<std::uint8_t>(*input.cause) : 0u);
    put_flag(out, input.cause_cleared);
    put_u8(out, static_cast<std::uint8_t>(transition.outcome));
    put_flag(out, transition.invalid_reason.has_value());
    put_u8(out,
           transition.invalid_reason ? static_cast<std::uint8_t>(*transition.invalid_reason) : 0u);
    put_flag(out, transition.exit_requested);
    return out;
}

std::optional<d::TradingTransition>
decode_trading_transition(std::span<const std::uint8_t> payload) noexcept
{
    Reader in{payload};
    if (in.u8() != trading_transition_format_version) {
        return std::nullopt;
    }
    const auto from = static_cast<d::GlobalTradingState>(in.u8());
    const auto to = static_cast<d::GlobalTradingState>(in.u8());
    const auto event = static_cast<d::TradingEvent>(in.u8());
    const d::Timestamp at{in.i64()};
    const bool has_operator = in.flag();
    const std::uint64_t operator_value = in.u64();
    const bool has_mode = in.flag();
    const auto mode = static_cast<d::GlobalTradingState>(in.u8());
    const bool has_cause = in.flag();
    const auto cause = static_cast<d::FailClosedCause>(in.u8());
    const bool cause_cleared = in.flag();
    const auto outcome = static_cast<d::TradingTransitionOutcome>(in.u8());
    const bool has_reason = in.flag();
    const auto reason = static_cast<d::TradingInvalidReason>(in.u8());
    const bool exit_requested = in.flag();
    if (!in.ok() || !in.at_end() || !is_defined(from) || !is_defined(to) || !is_defined(event) ||
        !is_defined(outcome) || (!has_operator && operator_value != 0u) ||
        (has_mode && !is_defined(mode)) || (!has_mode && static_cast<std::uint8_t>(mode) != 0u) ||
        (has_cause && !is_defined(cause)) ||
        (!has_cause && static_cast<std::uint8_t>(cause) != 0u) ||
        (has_reason && !is_defined(reason)) ||
        (!has_reason && static_cast<std::uint8_t>(reason) != 0u)) {
        return std::nullopt;
    }
    d::TradingInput input{event,
                          at,
                          has_operator ? std::optional<d::OperatorId>{d::OperatorId{operator_value}}
                                       : std::nullopt,
                          has_mode ? std::optional<d::GlobalTradingState>{mode} : std::nullopt,
                          has_cause ? std::optional<d::FailClosedCause>{cause} : std::nullopt,
                          cause_cleared};
    return d::TradingTransition{from,
                                to,
                                input,
                                outcome,
                                has_reason ? std::optional<d::TradingInvalidReason>{reason}
                                           : std::nullopt,
                                exit_requested};
}

// ---------------------------------------------------------------------------
// KillSwitchController
// ---------------------------------------------------------------------------

std::optional<KillSwitchController>
KillSwitchController::create(audit::JournalWriter& journal, execution::ExecutionPort& port,
                             SecondarySink& sink, const d::Clock& clock, d::ProducerId producer,
                             d::KillSwitchEpoch first_epoch) noexcept
{
    if (!producer.is_valid() || !first_epoch.is_valid()) {
        return std::nullopt;
    }
    return KillSwitchController{journal, port, sink, clock, producer, first_epoch};
}

KillSwitchController::KillSwitchController(audit::JournalWriter& journal,
                                           execution::ExecutionPort& port, SecondarySink& sink,
                                           const d::Clock& clock, d::ProducerId producer,
                                           d::KillSwitchEpoch first_epoch) noexcept
    : journal_{&journal}, port_{&port}, sink_{&sink}, clock_{&clock}, producer_{producer},
      epoch_{first_epoch}
{
}

ActivationReport
KillSwitchController::activate_by_operator(d::OperatorId operator_id, std::string_view reason,
                                           d::TradingStateMachine& trading) noexcept
{
    const std::optional<d::OperatorId> recorded =
        operator_id.is_valid() ? std::optional<d::OperatorId>{operator_id} : std::nullopt;
    ActivationReport report = activate(ActivationSource::OPERATOR_COMMAND,
                                       d::FailClosedCause::KILL_SWITCH, recorded, reason, trading);
    report.operator_recorded = recorded.has_value();
    report.reason_truncated = reason.size() > max_reason_bytes;
    return report;
}

ActivationReport KillSwitchController::activate_on_trigger(d::FailClosedCause cause,
                                                           d::TradingStateMachine& trading) noexcept
{
    const d::FailClosedCause applied = is_defined(cause) ? cause : d::FailClosedCause::KILL_SWITCH;
    return activate(ActivationSource::FAIL_CLOSED_TRIGGER, applied, std::nullopt, {}, trading);
}

ActivationReport
KillSwitchController::activate_on_loss_breach(d::TradingStateMachine& trading) noexcept
{
    return activate(ActivationSource::LOSS_LIMIT_BREACH, d::FailClosedCause::KILL_SWITCH,
                    std::nullopt, {}, trading);
}

ActivationReport KillSwitchController::activate(ActivationSource source, d::FailClosedCause cause,
                                                std::optional<d::OperatorId> operator_id,
                                                std::string_view reason,
                                                d::TradingStateMachine& trading) noexcept
{
    const d::Timestamp now = clock_->now();

    // 1. The latch, before anything that can fail, and a new epoch on every
    // activation (TPLAT-052): every request issued before it is now stale. At
    // the top of the range the epoch stays, and reset() is refused for good.
    const bool newly = !active_;
    if (newly) {
        active_ = true;
        activated_at_ = now;
        cause_ = cause;
        source_ = source;
    }
    if (const auto next = epoch_.next()) {
        epoch_ = *next;
    }

    // 2. The trading state (HALTED or DISABLED).
    const d::GlobalTradingState before = trading.state();
    const d::TradingTransition transition = trading.apply(d::TradingInput::trigger(cause, now));

    ActivationReport report{newly,           source, cause, now,          transition,
                            empty_summary(), 0u,     0u,    std::nullopt, operator_id.has_value(),
                            false,           false};

    // 3-5. Journal, cancels, alert.
    try {
        const KillSwitchRecord activation{
            KillSwitchAction::ACTIVATED,
            source,
            cause,
            operator_id,
            now,
            before,
            transition.to,
            saturate_u32(working_.size()),
            0u,
            0u,
            std::string{reason.substr(0, reason.size() < max_reason_bytes ? reason.size()
                                                                          : max_reason_bytes)}};
        const d::AuditEventType type = source == ActivationSource::OPERATOR_COMMAND
                                           ? d::AuditEventType::OPERATOR_ACTION
                                           : d::AuditEventType::ALERT;
        finish_activation(report, activation, type);
    } catch (...) {
        report.internal_failure = true;
    }
    return report;
}

void KillSwitchController::finish_activation(ActivationReport& report,
                                             const KillSwitchRecord& activation,
                                             d::AuditEventType activation_type)
{
    (void)journal_record(activation_type, activation, &report);
    (void)journal_transition(report.transition, report);

    report.cancels = send_cancels();

    KillSwitchRecord summary = activation;
    summary.action = KillSwitchAction::CANCEL_SUMMARY;
    summary.state_before = report.transition.to;
    summary.working_orders = report.cancels.working_orders;
    summary.cancels_sent = report.cancels.sent;
    summary.cancels_failed =
        saturate_u32(report.cancels.failures.size() + report.cancels.in_flight_failures.size());
    (void)journal_record(d::AuditEventType::ALERT, summary, &report);
}

CancelSummary KillSwitchController::empty_summary() const noexcept
{
    return CancelSummary{
        saturate_u32(working_.size()), saturate_u32(in_flight_.size()), 0u, {}, {}, {}, {}, false};
}

CancelSummary KillSwitchController::send_cancels()
{
    CancelSummary summary = empty_summary();
    for (const std::uint64_t id : working_) {
        if (cancel_sent_.contains(id)) {
            continue;
        }
        // In-flight orders are cancelled at once too, but listed apart
        // (ADR-0003 D11).
        const bool in_flight = in_flight_.contains(id);
        // Recorded before the send, so that an allocation failure can never
        // leave a sent cancel unrecorded (it would be sent twice).
        cancel_sent_.insert(id);
        const std::optional<execution::ExecutionError> error =
            port_->request_cancel(d::OrderId{id});
        if (!error) {
            if (summary.sent < std::numeric_limits<std::uint32_t>::max()) {
                ++summary.sent;
            }
            try {
                (in_flight ? summary.in_flight_sent : summary.sent_orders)
                    .push_back(d::OrderId{id});
            } catch (...) {
                summary.lists_truncated = true;
            }
            continue;
        }
        cancel_sent_.erase(id);
        try {
            (in_flight ? summary.in_flight_failures : summary.failures)
                .push_back(CancelFailure{d::OrderId{id}, *error});
        } catch (...) {
            summary.lists_truncated = true;
        }
    }
    return summary;
}

CancelSummary KillSwitchController::request_cancels() noexcept
{
    if (!active_) {
        return empty_summary();
    }
    try {
        return send_cancels();
    } catch (...) {
        CancelSummary summary = empty_summary();
        summary.lists_truncated = true;
        return summary;
    }
}

void KillSwitchController::note_failure(ActivationReport* report,
                                        const audit::JournalFailure& failure) noexcept
{
    if (report != nullptr && !report->journal_failure) {
        report->journal_failure = failure;
    }
}

bool KillSwitchController::journal_record(d::AuditEventType type, const KillSwitchRecord& record,
                                          ActivationReport* report)
{
    std::optional<audit::JournalFailure> failure;
    auto payload = encode_kill_switch_record(record);
    if (!payload) {
        failure = audit::JournalFailure{audit::JournalError::INVALID_ENTRY, 0u, 0u};
    } else {
        const audit::JournalEntry entry{record.at, producer_, type, std::move(*payload)};
        const auto appended = journal_->append(entry);
        if (appended.has_value()) {
            if (report != nullptr) {
                ++report->records_journaled;
            }
            return true;
        }
        failure = appended.failure();
    }
    note_failure(report, *failure);
    sink_->record_emergency(
        EmergencyRecord{type, record.at, record, std::nullopt, std::nullopt, *failure});
    if (report != nullptr) {
        ++report->records_to_secondary;
    }
    return false;
}

bool KillSwitchController::journal_transition(const d::TradingTransition& transition,
                                              ActivationReport& report)
{
    std::optional<audit::JournalFailure> failure;
    auto payload = encode_trading_transition(transition);
    if (!payload) {
        failure = audit::JournalFailure{audit::JournalError::INVALID_ENTRY, 0u, 0u};
    } else {
        const audit::JournalEntry entry{transition.input.at, producer_,
                                        d::AuditEventType::TRADING_STATE_TRANSITION,
                                        std::move(*payload)};
        const auto appended = journal_->append(entry);
        if (appended.has_value()) {
            ++report.records_journaled;
            return true;
        }
        failure = appended.failure();
    }
    note_failure(&report, *failure);
    sink_->record_emergency(EmergencyRecord{d::AuditEventType::TRADING_STATE_TRANSITION,
                                            transition.input.at, std::nullopt, transition,
                                            std::nullopt, *failure});
    ++report.records_to_secondary;
    return false;
}

std::optional<KillSwitchError>
KillSwitchController::reset(const OperatorAuthority& authority, std::string_view reason,
                            const d::TradingStateMachine& trading) noexcept
{
    if (!authority.operator_id().is_valid()) {
        return KillSwitchError::INVALID_OPERATOR;
    }
    if (reason.empty() || reason.size() > max_reason_bytes) {
        return KillSwitchError::INVALID_REASON;
    }
    if (!active_ || !cause_ || !source_) {
        return KillSwitchError::NOT_ACTIVE;
    }
    // The reset moves the epoch forward too (TPLAT-052), so a request issued
    // while the latch was set can never become current.
    const std::optional<d::KillSwitchEpoch> next_epoch = epoch_.next();
    if (!next_epoch) {
        return KillSwitchError::EPOCH_EXHAUSTED;
    }
    const d::Timestamp now = clock_->now();
    try {
        const KillSwitchRecord record{KillSwitchAction::RESET,
                                      ActivationSource::OPERATOR_COMMAND,
                                      *cause_,
                                      authority.operator_id(),
                                      now,
                                      trading.state(),
                                      trading.state(),
                                      saturate_u32(working_.size()),
                                      saturate_u32(cancel_sent_.size()),
                                      0u,
                                      std::string{reason}};
        // The reset is durable before the latch clears (section 3: the
        // re-enable is recorded).
        if (!journal_record(d::AuditEventType::OPERATOR_ACTION, record, nullptr)) {
            return KillSwitchError::JOURNAL_UNAVAILABLE;
        }
    } catch (...) {
        return KillSwitchError::RESOURCE_EXHAUSTED;
    }
    active_ = false;
    epoch_ = *next_epoch;
    activated_at_.reset();
    cause_.reset();
    source_.reset();
    return std::nullopt;
}

d::TradingInput KillSwitchController::recovery_input(d::OperatorId operator_id) const noexcept
{
    return d::TradingInput::recovery(operator_id, !active_, clock_->now());
}

std::optional<KillSwitchError>
KillSwitchController::register_working_order(d::OrderId client_order_id) noexcept
{
    return add_working(client_order_id, false);
}

std::optional<KillSwitchError> KillSwitchController::add_working(d::OrderId client_order_id,
                                                                 bool in_flight) noexcept
{
    if (!client_order_id.is_valid()) {
        return KillSwitchError::INVALID_ORDER;
    }
    if (active_) {
        return KillSwitchError::KILL_SWITCH_ACTIVE;
    }
    if (working_.contains(client_order_id.value())) {
        return KillSwitchError::DUPLICATE_ORDER;
    }
    try {
        working_.insert(client_order_id.value());
        if (in_flight) {
            in_flight_.insert(client_order_id.value());
        }
    } catch (...) {
        working_.erase(client_order_id.value());
        return KillSwitchError::RESOURCE_EXHAUSTED;
    }
    return std::nullopt;
}

std::optional<KillSwitchError>
KillSwitchController::order_terminal(d::OrderId client_order_id) noexcept
{
    if (working_.erase(client_order_id.value()) == 0u) {
        return KillSwitchError::UNKNOWN_ORDER;
    }
    in_flight_.erase(client_order_id.value());
    cancel_sent_.erase(client_order_id.value());
    return std::nullopt;
}

std::optional<KillSwitchError>
KillSwitchController::order_acknowledged(d::OrderId client_order_id) noexcept
{
    if (!working_.contains(client_order_id.value())) {
        return KillSwitchError::UNKNOWN_ORDER;
    }
    in_flight_.erase(client_order_id.value());
    return std::nullopt;
}

std::optional<KillSwitchError>
KillSwitchController::cancel_rejected(d::OrderId client_order_id) noexcept
{
    if (!working_.contains(client_order_id.value())) {
        return KillSwitchError::UNKNOWN_ORDER;
    }
    cancel_sent_.erase(client_order_id.value());
    return std::nullopt;
}

// ---------------------------------------------------------------------------
// Send gate (TPLAT-052; ADR-0003 D9-D11)
// ---------------------------------------------------------------------------

SendResult KillSwitchController::send(const d::ExecutionRequest& request) noexcept
{
    // The latch first, then the epoch; both in this call, before submit().
    if (active_) {
        return block(request, SendRefusal::LATCH_SET);
    }
    if (request.kill_switch_epoch() != epoch_) {
        return block(request, SendRefusal::EPOCH_MISMATCH);
    }
    const d::OrderId id = request.client_order_id();
    if (const auto error = add_working(id, true)) {
        return SendResult{SendStatus::NOT_REGISTERED, std::nullopt, error, std::nullopt,
                          std::nullopt};
    }
    // The only production call of ExecutionPort::submit() (ADR-0003 D9(b)).
    if (const auto error = port_->submit(request)) {
        working_.erase(id.value());
        in_flight_.erase(id.value());
        return SendResult{SendStatus::PORT_REFUSED, std::nullopt, std::nullopt, error,
                          std::nullopt};
    }
    return SendResult{SendStatus::SENT, std::nullopt, std::nullopt, std::nullopt, std::nullopt};
}

SendResult KillSwitchController::block(const d::ExecutionRequest& request,
                                       SendRefusal refusal) noexcept
{
    const BlockedSendRecord record{refusal,
                                   request.client_order_id(),
                                   request.decision_id(),
                                   request.intent_id(),
                                   request.kill_switch_epoch(),
                                   epoch_,
                                   clock_->now()};
    SendResult result{SendStatus::BLOCKED, refusal, std::nullopt, std::nullopt, std::nullopt};
    std::optional<audit::JournalFailure> failure;
    try {
        auto payload = encode_blocked_send(record);
        if (!payload) {
            failure = audit::JournalFailure{audit::JournalError::INVALID_ENTRY, 0u, 0u};
        } else {
            const audit::JournalEntry entry{record.at, producer_,
                                            d::AuditEventType::BLOCKED_BY_KILL_SWITCH,
                                            std::move(*payload)};
            const auto appended = journal_->append(entry);
            if (!appended.has_value()) {
                failure = appended.failure();
            }
        }
    } catch (...) {
        failure = audit::JournalFailure{audit::JournalError::RESOURCE_EXHAUSTED, 0u, 0u};
    }
    if (failure) {
        sink_->record_emergency(EmergencyRecord{d::AuditEventType::BLOCKED_BY_KILL_SWITCH,
                                                record.at, std::nullopt, std::nullopt, record,
                                                *failure});
        result.journal_failure = failure;
    }
    return result;
}

}  // namespace trading_platform::kill_switch
