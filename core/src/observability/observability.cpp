#include <trading_platform/observability/observability.hpp>

#include <initializer_list>
#include <limits>
#include <new>
#include <stdexcept>
#include <utility>

namespace trading_platform::observability {

namespace {

namespace d = trading_platform::domain;

constexpr std::uint64_t counter_max = std::numeric_limits<std::uint64_t>::max();

// Index of an enumerator in its counter array, or nullopt if undefined.
template <typename Enum>
constexpr std::optional<std::size_t> index_of(Enum v, std::size_t count) noexcept
{
    const auto i = static_cast<std::size_t>(v);
    if (i >= count) {
        return std::nullopt;
    }
    return i;
}

constexpr std::int64_t clamp_to_i64(std::uint64_t v) noexcept
{
    constexpr auto max = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
    return static_cast<std::int64_t>(v > max ? max : v);
}

constexpr bool is_defined_state(d::GlobalTradingState v) noexcept
{
    return static_cast<std::size_t>(v) < trading_state_count;
}

// Appends `name{labels} value\n`; labels may be empty.
void line(std::string& out, std::string_view name, std::string_view labels, std::uint64_t value)
{
    out.append(name);
    if (!labels.empty()) {
        out.push_back('{');
        out.append(labels);
        out.push_back('}');
    }
    out.push_back(' ');
    out.append(std::to_string(value));
    out.push_back('\n');
}

std::string label(std::string_view key, std::string_view value)
{
    std::string text;
    text.append(key);
    text.append("=\"");
    text.append(value);
    text.push_back('"');
    return text;
}

}  // namespace

// ---------------------------------------------------------------------------
// RecordingAlertSink and Metrics
// ---------------------------------------------------------------------------

void RecordingAlertSink::on_alert(const Alert& alert) noexcept
{
    try {
        alerts_.push_back(alert);
    } catch (const std::bad_alloc&) {
        if (dropped_ != counter_max) {
            ++dropped_;
        }
    }
}

std::uint64_t Metrics::kill_switch_records() const noexcept
{
    std::uint64_t total = 0;
    for (const auto type : {d::AuditEventType::ALERT, d::AuditEventType::OPERATOR_ACTION,
                            d::AuditEventType::TRADING_STATE_TRANSITION}) {
        const std::uint64_t n = journal_records_by_type[static_cast<std::size_t>(type)];
        total = n > counter_max - total ? counter_max : total + n;
    }
    return total;
}

// ---------------------------------------------------------------------------
// Collector
// ---------------------------------------------------------------------------

ObservabilityCollector::ObservabilityCollector(ObservabilityConfig config, AlertSink* sink) noexcept
    : config_{config}, sink_{sink}
{
}

void ObservabilityCollector::bump(std::uint64_t& counter) noexcept { add(counter, 1); }

void ObservabilityCollector::add(std::uint64_t& counter, std::uint64_t amount) noexcept
{
    if (amount > counter_max - counter) {
        counter = counter_max;
        if (metrics_.counter_saturations != counter_max) {
            ++metrics_.counter_saturations;
        }
        return;
    }
    counter += amount;
}

void ObservabilityCollector::raise(AlertKind kind, d::Timestamp at, std::int64_t value,
                                   std::optional<d::GlobalTradingState> trading_state,
                                   std::optional<d::FailClosedCause> cause,
                                   std::optional<d::InstrumentId> instrument) noexcept
{
    const AlertSeverity severity = severity_of(kind);
    bump(metrics_.alerts_by_severity[static_cast<std::size_t>(severity)]);
    if (sink_ != nullptr) {
        sink_->on_alert(Alert{kind, severity, at, trading_state, cause, instrument, value});
    }
}

void ObservabilityCollector::count_decision(d::RiskDecisionType type,
                                            std::optional<d::RejectionCode> primary,
                                            std::span<const d::RejectionCode> secondary) noexcept
{
    bump(metrics_.intent_evaluations);
    // Anything that is not an approval counts as a rejection (fail closed).
    bump(type == d::RiskDecisionType::APPROVED ? metrics_.approvals : metrics_.rejections);
    if (primary) {
        if (const auto i = index_of(*primary, rejection_code_count)) {
            bump(metrics_.rejections_by_primary_code[*i]);
        }
    }
    for (const d::RejectionCode code : secondary) {
        if (const auto i = index_of(code, rejection_code_count)) {
            bump(metrics_.rejections_by_secondary_code[*i]);
        }
    }
}

void ObservabilityCollector::observe(const d::RiskDecision& decision) noexcept
{
    count_decision(decision.type(), decision.primary_code(), decision.secondary_codes());
}

void ObservabilityCollector::observe(const d::TradingTransition& transition) noexcept
{
    const d::Timestamp at = transition.input.at;
    const d::GlobalTradingState to = transition.to;
    const std::optional<d::FailClosedCause> cause = transition.input.cause;
    bump(metrics_.trading_transitions);
    if (is_defined_state(to)) {
        bump(metrics_.trading_entries_by_state[static_cast<std::size_t>(to)]);
        metrics_.current_trading_state = to;
    } else {
        bump(metrics_.trading_states_undefined);
    }
    if (transition.input.event == d::TradingEvent::FAIL_CLOSED_TRIGGER && cause) {
        if (const auto i = index_of(*cause, fail_closed_cause_count)) {
            bump(metrics_.fail_closed_triggers_by_cause[*i]);
        }
    }
    const bool invalid = transition.outcome != d::TradingTransitionOutcome::APPLIED;
    if (invalid) {
        bump(metrics_.trading_transitions_invalid);
        const std::int64_t reason =
            transition.invalid_reason ? static_cast<std::int64_t>(*transition.invalid_reason) : 0;
        raise(AlertKind::TRADING_TRANSITION_INVALID, at, reason, to, cause);
    }
    if (d::is_future_unauthorized(to) || d::is_future_unauthorized(transition.from)) {
        raise(AlertKind::FUTURE_MODE_OBSERVED, at, 0, to, cause);
    }
    if (to == d::GlobalTradingState::HALTED) {
        raise(AlertKind::TRADING_HALTED, at, 0, to, cause);
    } else if (to == d::GlobalTradingState::DISABLED) {
        raise(AlertKind::TRADING_DISABLED, at, 0, to, cause);
    } else if (!invalid && transition.from != to) {
        raise(AlertKind::TRADING_STATE_CHANGED, at, 0, to, cause);
    }
}

void ObservabilityCollector::observe(const d::OrderEvent& event) noexcept
{
    const auto i = index_of(event.type(), order_event_type_count);
    if (!i) {
        bump(metrics_.order_events_undefined);
        return;
    }
    bump(metrics_.order_events_by_type[*i]);
    if (event.type() == d::OrderEventType::SEND_UNKNOWN) {
        raise(AlertKind::ORDER_STATE_UNKNOWN, event.event_time(),
              clamp_to_i64(event.client_order_id().value()));
    }
}

void ObservabilityCollector::observe(const d::MarketEvent& event) noexcept
{
    const auto i = index_of(event.type(), market_event_type_count);
    if (!i) {
        bump(metrics_.market_events_undefined);
        return;
    }
    bump(metrics_.market_events_by_type[*i]);
    const d::Timestamp at = event.receive_time();
    const std::uint64_t sequence = event.feed_sequence().value();
    try {
        const auto [it, inserted] =
            last_feed_sequence_.try_emplace(event.header().producer().value(), sequence);
        if (!inserted) {
            const std::uint64_t last = it->second;
            if (sequence <= last) {
                // Out of order or repeated: counted, and the book is not updated.
                bump(metrics_.market_sequence_regressions);
                raise(AlertKind::MARKET_SEQUENCE_ANOMALY, at, clamp_to_i64(sequence), std::nullopt,
                      std::nullopt, event.instrument());
                return;
            }
            if (sequence != last + 1) {
                bump(metrics_.market_sequence_gaps);
                raise(AlertKind::MARKET_SEQUENCE_ANOMALY, at, clamp_to_i64(sequence), std::nullopt,
                      std::nullopt, event.instrument());
            }
            it->second = sequence;
        }
        if (event.type() == d::MarketEventType::TRADE) {
            return;
        }
        Book& book = books_[event.instrument().value()];
        if (event.type() == d::MarketEventType::BEST_BID) {
            book.bid = event.price();
        } else {
            book.ask = event.price();
        }
        if (book.bid && book.ask && !(*book.bid < *book.ask)) {
            bump(metrics_.market_book_crossed);
            raise(AlertKind::MARKET_BOOK_CROSSED, at, 0, std::nullopt, std::nullopt,
                  event.instrument());
        }
    } catch (const std::bad_alloc&) {
        bump(metrics_.internal_failures);
    }
}

void ObservabilityCollector::observe(const d::MarketState& state) noexcept
{
    bump(metrics_.market_states);
    const d::Timestamp at = state.as_of();
    const d::Duration age = state.age();
    if (age > config_.stale_error_age()) {
        bump(metrics_.market_stale_error);
        raise(AlertKind::MARKET_DATA_STALE_ERROR, at, age.nanoseconds(), std::nullopt, std::nullopt,
              state.instrument());
    } else if (age > config_.stale_warning_age()) {
        bump(metrics_.market_stale_warning);
        raise(AlertKind::MARKET_DATA_STALE_WARNING, at, age.nanoseconds(), std::nullopt,
              std::nullopt, state.instrument());
    }
    const d::MarketValidity validity = state.validity();
    if (!validity.price_valid || !validity.in_sequence) {
        bump(metrics_.market_states_invalid);
        raise(AlertKind::MARKET_DATA_INVALID, at, 0, std::nullopt, std::nullopt,
              state.instrument());
    }
    if (!validity.not_crossed) {
        bump(metrics_.market_states_crossed);
        raise(AlertKind::MARKET_BOOK_CROSSED, at, 0, std::nullopt, std::nullopt,
              state.instrument());
    }
}

void ObservabilityCollector::observe(const d::ReconciliationResult& result) noexcept
{
    const bool match = result.status() == d::ReconciliationStatus::MATCH;
    bump(metrics_.reconciliations_by_status[match ? 0 : 1]);
    add(metrics_.reconciliation_discrepancies, result.discrepancy_count());
    if (!match) {
        raise(AlertKind::RECONCILIATION_MISMATCH, result.as_of(),
              clamp_to_i64(result.discrepancy_count()));
    }
}

void ObservabilityCollector::observe_emergency_record(d::AuditEventType type,
                                                      d::Timestamp at) noexcept
{
    bump(metrics_.emergency_records);
    raise(AlertKind::EMERGENCY_RECORD, at, static_cast<std::int64_t>(type));
}

void ObservabilityCollector::ingest(const audit::JournalRecord& record) noexcept
{
    const std::uint64_t sequence = record.sequence.value();
    const d::Timestamp at = record.timestamp;
    const std::optional<std::uint64_t> last = metrics_.journal_last_sequence;
    if (last && sequence <= *last) {
        // Repeated or reordered: an anomaly, and not counted again.
        bump(metrics_.journal_sequence_anomalies);
        raise(AlertKind::JOURNAL_SEQUENCE_ANOMALY, at, clamp_to_i64(sequence));
        return;
    }
    const std::uint64_t expected = last ? *last + 1 : 1;  // *last < sequence <= max.
    if (sequence != expected) {
        bump(metrics_.journal_sequence_anomalies);
        raise(AlertKind::JOURNAL_SEQUENCE_ANOMALY, at, clamp_to_i64(sequence));
    }
    metrics_.journal_last_sequence = sequence;
    bump(metrics_.journal_records);
    if (!audit::is_defined(record.type)) {
        bump(metrics_.journal_records_undefined_type);
        raise(AlertKind::JOURNAL_RECORD_UNDECODABLE, at, clamp_to_i64(sequence));
        return;
    }
    bump(metrics_.journal_records_by_type[static_cast<std::size_t>(record.type)]);
    if (record.type != d::AuditEventType::RISK_DECISION) {
        return;
    }
    const auto decoded = audit::decode_risk_decision(record.payload);
    if (!decoded.has_value()) {
        bump(metrics_.journal_risk_decisions_undecodable);
        raise(AlertKind::JOURNAL_RECORD_UNDECODABLE, at, clamp_to_i64(sequence));
        return;
    }
    const audit::RiskDecisionRecord& decision = decoded.value();
    count_decision(decision.type, decision.primary_code, decision.secondary_codes);
}

void ObservabilityCollector::ingest(std::span<const audit::JournalRecord> records) noexcept
{
    for (const audit::JournalRecord& record : records) {
        ingest(record);
    }
}

std::optional<audit::JournalFailure>
ObservabilityCollector::ingest_all(const audit::JournalReader& reader, d::Timestamp at) noexcept
{
    const auto read = reader.read_all();
    if (!read.has_value()) {
        const audit::JournalFailure failure = read.failure();
        bump(metrics_.journal_read_failures);
        raise(AlertKind::JOURNAL_READ_FAILED, at, clamp_to_i64(failure.record_number));
        return failure;
    }
    for (const audit::JournalRecord& record : read.value()) {
        const std::optional<std::uint64_t> last = metrics_.journal_last_sequence;
        if (last && record.sequence.value() <= *last) {
            continue;  // Already ingested by an earlier call.
        }
        ingest(record);
    }
    return std::nullopt;
}

std::optional<std::string> ObservabilityCollector::snapshot() const noexcept
{
    try {
        const Metrics& m = metrics_;
        std::string out;
        out.append("# trading_platform observability snapshot v1\n");

        line(out, "tp_intent_evaluations_total", "", m.intent_evaluations);
        line(out, "tp_risk_decisions_total", label("decision", "APPROVED"), m.approvals);
        line(out, "tp_risk_decisions_total", label("decision", "REJECTED"), m.rejections);
        for (const auto code : d::all_rejection_codes) {
            const auto i = static_cast<std::size_t>(code);
            line(out, "tp_risk_rejections_total",
                 label("code", d::to_string(code)) + "," + label("role", "primary"),
                 m.rejections_by_primary_code[i]);
        }
        for (const auto code : d::all_rejection_codes) {
            const auto i = static_cast<std::size_t>(code);
            line(out, "tp_risk_rejections_total",
                 label("code", d::to_string(code)) + "," + label("role", "secondary"),
                 m.rejections_by_secondary_code[i]);
        }

        for (const auto type : all_order_event_types) {
            line(out, "tp_order_events_total", label("type", label_of(type)),
                 m.order_events_by_type[static_cast<std::size_t>(type)]);
        }
        line(out, "tp_order_events_undefined_total", "", m.order_events_undefined);

        for (const auto type : all_market_event_types) {
            line(out, "tp_market_events_total", label("type", label_of(type)),
                 m.market_events_by_type[static_cast<std::size_t>(type)]);
        }
        line(out, "tp_market_events_undefined_total", "", m.market_events_undefined);
        line(out, "tp_market_sequence_gaps_total", "", m.market_sequence_gaps);
        line(out, "tp_market_sequence_regressions_total", "", m.market_sequence_regressions);
        line(out, "tp_market_book_crossed_total", "", m.market_book_crossed);
        line(out, "tp_market_states_total", "", m.market_states);
        line(out, "tp_market_states_stale_total", label("level", "WARNING"),
             m.market_stale_warning);
        line(out, "tp_market_states_stale_total", label("level", "ERROR"), m.market_stale_error);
        line(out, "tp_market_states_invalid_total", "", m.market_states_invalid);
        line(out, "tp_market_states_crossed_total", "", m.market_states_crossed);

        for (const auto status :
             {d::ReconciliationStatus::MATCH, d::ReconciliationStatus::MISMATCH}) {
            line(out, "tp_reconciliations_total", label("status", label_of(status)),
                 m.reconciliations_by_status[static_cast<std::size_t>(status)]);
        }
        line(out, "tp_reconciliation_discrepancies_total", "", m.reconciliation_discrepancies);

        line(out, "tp_trading_transitions_total", "", m.trading_transitions);
        line(out, "tp_trading_transitions_invalid_total", "", m.trading_transitions_invalid);
        line(out, "tp_trading_states_undefined_total", "", m.trading_states_undefined);
        for (const auto state : d::all_global_trading_states) {
            line(out, "tp_trading_state_entries_total", label("state", d::to_string(state)),
                 m.trading_entries_by_state[static_cast<std::size_t>(state)]);
        }
        for (const auto cause : d::all_fail_closed_causes) {
            line(out, "tp_fail_closed_triggers_total", label("cause", d::to_string(cause)),
                 m.fail_closed_triggers_by_cause[static_cast<std::size_t>(cause)]);
        }
        line(out, "tp_trading_state_current",
             label("state", m.current_trading_state ? d::to_string(*m.current_trading_state)
                                                    : std::string_view{"NONE"}),
             1);

        line(out, "tp_journal_records_total", "", m.journal_records);
        for (std::size_t i = 0; i < audit_event_type_count; ++i) {
            const auto type = static_cast<d::AuditEventType>(i);
            line(out, "tp_journal_records_by_type_total", label("type", label_of(type)),
                 m.journal_records_by_type[i]);
        }
        line(out, "tp_journal_records_undefined_type_total", "", m.journal_records_undefined_type);
        line(out, "tp_journal_last_sequence", "", m.journal_last_sequence.value_or(0));
        line(out, "tp_journal_sequence_anomalies_total", "", m.journal_sequence_anomalies);
        line(out, "tp_journal_risk_decisions_undecodable_total", "",
             m.journal_risk_decisions_undecodable);
        line(out, "tp_journal_read_failures_total", "", m.journal_read_failures);
        line(out, "tp_kill_switch_records_total", "", m.kill_switch_records());
        line(out, "tp_emergency_records_total", "", m.emergency_records);

        for (const auto severity : all_alert_severities) {
            line(out, "tp_alerts_total", label("severity", to_string(severity)),
                 m.alerts_by_severity[static_cast<std::size_t>(severity)]);
        }
        line(out, "tp_counter_saturations_total", "", m.counter_saturations);
        line(out, "tp_internal_failures_total", "", m.internal_failures);
        return out;
    } catch (const std::bad_alloc&) {
        return std::nullopt;
    } catch (const std::length_error&) {
        return std::nullopt;
    }
}

}  // namespace trading_platform::observability
