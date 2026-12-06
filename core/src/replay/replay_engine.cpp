// Deterministic replay engine (TPLAT-022). See
// include/trading_platform/replay/replay_engine.hpp for the steps and rules.

#include <trading_platform/audit/journal.hpp>
#include <trading_platform/audit/sha256.hpp>
#include <trading_platform/replay/replay_engine.hpp>
#include <trading_platform/rms/config_loader.hpp>
#include <trading_platform/rms/risk_engine.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <set>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

namespace trading_platform::replay {

namespace d = domain;

namespace {

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

ReplayFailure fail(ReplayError error, std::uint64_t record_number = 0)
{
    return ReplayFailure{error, record_number, std::nullopt, std::nullopt, std::nullopt};
}

bool valid_build_field(std::string_view text) noexcept
{
    if (text.empty() || text.size() > max_build_field_bytes) {
        return false;
    }
    return std::all_of(text.begin(), text.end(), [](char c) { return c >= ' ' && c <= '~'; });
}

std::optional<rms::ExecutionHealth> execution_health_from(std::uint8_t v) noexcept
{
    switch (v) {
    case static_cast<std::uint8_t>(rms::ExecutionHealth::HEALTHY):
        return rms::ExecutionHealth::HEALTHY;
    case static_cast<std::uint8_t>(rms::ExecutionHealth::DEGRADED):
        return rms::ExecutionHealth::DEGRADED;
    case static_cast<std::uint8_t>(rms::ExecutionHealth::DISCONNECTED):
        return rms::ExecutionHealth::DISCONNECTED;
    default:
        return std::nullopt;
    }
}

// value + 1, or nullopt at the top of the range.
std::optional<std::uint64_t> successor(std::uint64_t v) noexcept
{
    if (v == std::numeric_limits<std::uint64_t>::max()) {
        return std::nullopt;
    }
    return v + 1u;
}

// Appends the u32 little-endian length and then the payload to a digest.
void hash_payload(audit::Sha256& hasher, const std::vector<std::uint8_t>& payload)
{
    // Payloads are at most max_payload_bytes (1 MiB), so the length fits.
    const auto length = static_cast<std::uint32_t>(payload.size());
    const std::uint8_t prefix[4] = {
        static_cast<std::uint8_t>(length),
        static_cast<std::uint8_t>(length >> 8u),
        static_cast<std::uint8_t>(length >> 16u),
        static_cast<std::uint8_t>(length >> 24u),
    };
    hasher.update(std::span<const std::uint8_t>{prefix});
    hasher.update(std::span<const std::uint8_t>{payload});
}

// Offset of the first differing byte (the shorter length if one is a prefix
// of the other).
std::size_t first_difference(const std::vector<std::uint8_t>& a,
                             const std::vector<std::uint8_t>& b) noexcept
{
    const std::size_t n = std::min(a.size(), b.size());
    for (std::size_t i = 0; i < n; ++i) {
        if (a[i] != b[i]) {
            return i;
        }
    }
    return n;
}

// Journal port for the replay's RiskEngine: keeps only the last entry, so the
// recomputed decision can be compared with the recorded one. Never halts
// unless an entry cannot be encoded. No I/O.
class DecisionSink final : public audit::JournalWriter {
  public:
    DecisionSink() = default;

    [[nodiscard]] audit::JournalResult<audit::JournalRecord>
    append(const audit::JournalEntry& entry) noexcept override
    {
        const auto next = d::SequenceNumber{head_.record_count}.next();
        const std::uint64_t number = next ? next->value() : 0u;
        if (halted_) {
            return audit::JournalFailure{audit::JournalError::JOURNAL_HALTED, number, 0};
        }
        try {
            auto encoded = audit::encode_next_record(head_, entry);
            if (!encoded.has_value()) {
                halted_ = true;
                return encoded.failure();
            }
            last_ = entry;
            head_ = encoded.value().head_after;
            return std::move(encoded).value().record;
        } catch (...) {
            halted_ = true;
            return audit::JournalFailure{audit::JournalError::RESOURCE_EXHAUSTED, number, 0};
        }
    }

    [[nodiscard]] bool halted() const noexcept override { return halted_; }
    [[nodiscard]] audit::JournalHead head() const noexcept override { return head_; }

    // The entry appended since the last call, if any.
    std::optional<audit::JournalEntry> take_last() noexcept
    {
        std::optional<audit::JournalEntry> out = std::move(last_);
        last_.reset();
        return out;
    }

  private:
    audit::JournalHead head_ = audit::JournalHead::genesis();
    bool halted_ = false;
    std::optional<audit::JournalEntry> last_;
};

// Pass 1 result: every payload replay reads, decoded, and the identity of the
// original engine.
struct Decoded {
    std::vector<std::optional<audit::ConfigLifecycleRecord>> lifecycle;
    std::vector<std::optional<audit::RiskEvaluationInputRecord>> inputs;
    std::vector<std::optional<audit::RiskDecisionRecord>> decisions;
    rms::EngineIdentity identity;
    // Absent when the journal holds no approval.
    std::optional<d::OrderId> first_client_order_id;
};

// Pass 1 (header comment, step 3).
std::variant<Decoded, ReplayFailure> decode_all(const std::vector<audit::JournalRecord>& records)
{
    Decoded out{
        {},
        {},
        {},
        rms::EngineIdentity{d::ProducerId{1}, d::ContractId{1}, d::SequenceNumber{1},
                            d::RiskDecisionId{1}, d::OrderId{1}},
        std::nullopt,
    };
    out.lifecycle.resize(records.size());
    out.inputs.resize(records.size());
    out.decisions.resize(records.size());

    const auto malformed = [](const audit::JournalRecord& rec, const audit::JournalFailure& f) {
        ReplayFailure failure = fail(ReplayError::MALFORMED_PAYLOAD, rec.sequence.value());
        failure.journal_failure =
            audit::JournalFailure{f.error, rec.sequence.value(), f.byte_offset};
        return failure;
    };

    std::optional<d::ProducerId> producer;
    bool lists_live_orders = false;
    for (std::size_t i = 0; i < records.size(); ++i) {
        const audit::JournalRecord& rec = records[i];
        const std::span<const std::uint8_t> payload{rec.payload};
        switch (rec.type) {
        case d::AuditEventType::CONFIG_LIFECYCLE: {
            auto lc = audit::decode_config_lifecycle(payload);
            if (!lc.has_value()) {
                return malformed(rec, lc.failure());
            }
            out.lifecycle[i] = std::move(lc).value();
            break;
        }
        case d::AuditEventType::RISK_EVALUATION_INPUT: {
            auto input = audit::decode_risk_evaluation_input(payload);
            if (!input.has_value()) {
                return malformed(rec, input.failure());
            }
            // A version 1 input has no kill-switch epoch, which RMS now judges
            // (TPLAT-052): it cannot be re-evaluated faithfully.
            if (!input.value().kill_switch_epoch) {
                return fail(ReplayError::UNSUPPORTED_RECORD, rec.sequence.value());
            }
            lists_live_orders = lists_live_orders || !input.value().live_client_order_ids.empty();
            out.inputs[i] = std::move(input).value();
            break;
        }
        case d::AuditEventType::RISK_DECISION: {
            auto decoded = audit::decode_risk_decision(payload);
            if (!decoded.has_value()) {
                return malformed(rec, decoded.failure());
            }
            const audit::RiskDecisionRecord& dec = decoded.value();
            if (dec.format_version != audit::risk_decision_format_version ||
                (producer && dec.producer != *producer)) {
                return fail(ReplayError::UNSUPPORTED_RECORD, rec.sequence.value());
            }
            if (!producer) {
                producer = dec.producer;
                out.identity = rms::EngineIdentity{dec.producer, dec.contract_id, dec.sequence,
                                                   dec.decision_id, d::OrderId{1}};
            }
            if (!out.first_client_order_id && dec.client_order_id) {
                out.first_client_order_id = dec.client_order_id;
            }
            out.decisions[i] = std::move(decoded).value();
            break;
        }
        default:
            break;
        }
    }

    // The client order ID counter moves only on approval, so the first
    // approval's ID is where the original engine started. Without one it
    // matters only to RMS_DUPLICATE_ORDER, through the live client order IDs.
    if (out.first_client_order_id) {
        out.identity.first_client_order_id = *out.first_client_order_id;
    } else if (lists_live_orders) {
        return fail(ReplayError::IDENTITY_UNDETERMINED);
    }
    return out;
}

// The approval record of an accepted lifecycle record, rebuilt for the
// loader. nullopt if a field is not a valid identifier.
std::optional<rms::ConfigApprovalRecord> approval_of(const audit::ConfigLifecycleRecord& lc)
{
    const auto change_record = rms::ChangeRecordId::create(lc.change_record_id);
    const auto author = rms::ApprovalIdentity::create(lc.author);
    const auto approver = rms::ApprovalIdentity::create(lc.approver);
    if (!change_record || !author || !approver) {
        return std::nullopt;
    }
    return rms::ConfigApprovalRecord{lc.approved_version, lc.approved_checksum,
                                     *change_record,      *author,
                                     *approver,           lc.approved_at};
}

// Tracks the largest ID values seen, for NextIdentity.
struct IdHighWater {
    std::uint64_t contract_id = 0;
    std::uint64_t sequence = 0;
    std::uint64_t decision_id = 0;
    std::uint64_t client_order_id = 0;

    void contract(const d::ContractHeader& h) noexcept
    {
        contract_id = std::max(contract_id, h.id().value());
        sequence = std::max(sequence, h.sequence().value());
    }
};

}  // namespace

ReplayResult ReplayEngine::run(const ReplayRequest& request) noexcept
{
    try {
        // Step 1.
        if (!valid_build_field(request.build.source_sha) ||
            !valid_build_field(request.build.compiler_id)) {
            return fail(ReplayError::INVALID_BUILD_IDENTITY);
        }
        if (clock_.auto_step()) {
            return fail(ReplayError::INVALID_CLOCK);
        }
        if (host_.reachable_state() != d::ReachableTradingState::REPLAY) {
            return fail(ReplayError::NOT_IN_REPLAY);
        }

        // Step 2.
        auto read = journal_.read_all();
        if (!read.has_value()) {
            ReplayFailure failure =
                fail(ReplayError::JOURNAL_INVALID, read.failure().record_number);
            failure.journal_failure = read.failure();
            return failure;
        }
        const std::vector<audit::JournalRecord> records = std::move(read).value();
        if (!(audit::head_of(records) == request.expected_head)) {
            ReplayFailure failure =
                fail(ReplayError::JOURNAL_INVALID, request.expected_head.record_count);
            failure.journal_failure = audit::JournalFailure{audit::JournalError::HEAD_MISMATCH,
                                                            request.expected_head.record_count, 0};
            return failure;
        }

        // Step 3. CLOCK_REGRESSION records first (TPLAT-067).
        const auto time_order = audit::check_time_order(records);
        if (!time_order.has_value()) {
            ReplayFailure failure =
                fail(ReplayError::MALFORMED_PAYLOAD, time_order.failure().record_number);
            failure.journal_failure = time_order.failure();
            return failure;
        }
        auto pass_one = decode_all(records);
        if (const ReplayFailure* f = std::get_if<ReplayFailure>(&pass_one)) {
            return *f;
        }
        const Decoded& decoded = std::get<Decoded>(pass_one);

        // Step 4.
        const auto text_sha256 = audit::sha256(request.config_text);
        DecisionSink sink;
        std::optional<rms::LoadedRiskConfig> loaded;
        std::optional<rms::RiskEngine> engine;
        std::optional<std::size_t> pending;  // Index of an input awaiting its decision.

        audit::Sha256 recorded_digest;
        audit::Sha256 replayed_digest;
        std::set<std::uint64_t> seen_intents;
        std::vector<d::Timestamp> approval_times;
        std::optional<d::Timestamp> last_decision_time;
        IdHighWater high;
        ReplayReport report{
            request.build,
            request.expected_head,
            d::ConfigRecord{*d::ConfigVersion::create("-"), d::Sha256Digest::zero()},
            0,
            0,
            0,
            0,
            0,
            d::Sha256Digest::zero(),
            d::Sha256Digest::zero(),
            std::nullopt,
            ReconstructedRmsState{},
        };

        for (std::size_t i = 0; i < records.size(); ++i) {
            const audit::JournalRecord& rec = records[i];
            const std::uint64_t number = rec.sequence.value();
            ++report.records;

            if (rec.timestamp < clock_.peek()) {
                return fail(ReplayError::CLOCK_REGRESSION, number);
            }
            clock_.set_time(rec.timestamp);
            report.last_record_time = rec.timestamp;

            // A record after a CLOCK_REGRESSION record carries a clamped time,
            // not the clock reading RMS used: it cannot be re-evaluated.
            const bool activation =
                decoded.lifecycle[i] &&
                decoded.lifecycle[i]->stage == audit::ConfigLifecycleStage::ACTIVATION &&
                decoded.lifecycle[i]->outcome == audit::ConfigLifecycleOutcome::ACCEPTED;
            if (i > 0 && records[i - 1].type == d::AuditEventType::CLOCK_REGRESSION &&
                (activation || decoded.inputs[i] || decoded.decisions[i])) {
                return fail(ReplayError::CLOCK_REGRESSION, number);
            }

            if (decoded.lifecycle[i]) {
                const audit::ConfigLifecycleRecord& lc = *decoded.lifecycle[i];
                if (lc.stage != audit::ConfigLifecycleStage::ACTIVATION ||
                    lc.outcome != audit::ConfigLifecycleOutcome::ACCEPTED) {
                    ++report.other_records;
                    continue;
                }
                if (engine) {
                    return fail(ReplayError::UNSUPPORTED_RECORD, number);  // Single load.
                }
                const auto approval = approval_of(lc);
                if (!text_sha256 || !(*text_sha256 == lc.text_sha256) || !approval || !lc.config ||
                    !lc.effective_from) {
                    return fail(ReplayError::CONFIG_MISMATCH, number);
                }
                const auto parsed = rms::parse_risk_config(request.config_text, *approval);
                if (!parsed.has_value()) {
                    ReplayFailure failure = fail(ReplayError::CONFIG_REJECTED, number);
                    failure.config_failure = parsed.failure();
                    return failure;
                }
                auto activated = rms::activate_risk_config(parsed.value(), rec.timestamp);
                if (!activated.has_value()) {
                    ReplayFailure failure = fail(ReplayError::CONFIG_REJECTED, number);
                    failure.config_failure = activated.failure();
                    return failure;
                }
                loaded = std::move(activated).value();
                if (!(loaded->record == *lc.config) ||
                    loaded->effective_from != *lc.effective_from) {
                    return fail(ReplayError::CONFIG_MISMATCH, number);
                }
                engine.emplace(sink, clock_, loaded->config, loaded->record, decoded.identity);
                if (engine->config_error()) {
                    return fail(ReplayError::CONFIG_MISMATCH, number);
                }
                report.config = loaded->record;
                ++report.other_records;
                continue;
            }

            if (decoded.inputs[i]) {
                if (!engine) {
                    return fail(ReplayError::CONFIG_NOT_ACTIVATED, number);
                }
                if (pending) {
                    return fail(ReplayError::UNPAIRED_RECORD, number);
                }
                pending = i;
                continue;
            }

            if (!decoded.decisions[i]) {
                ++report.other_records;
                continue;
            }

            // A recorded decision: re-evaluate its input at the decision's time.
            const audit::RiskDecisionRecord& recorded = *decoded.decisions[i];
            if (!pending || !(decoded.inputs[*pending]->intent.intent_id() == recorded.intent_id)) {
                return fail(ReplayError::UNPAIRED_RECORD, number);
            }
            const audit::RiskEvaluationInputRecord& in = *decoded.inputs[*pending];
            const std::uint64_t input_number = records[*pending].sequence.value();
            pending.reset();
            // audit_api stores the health as a number; an undefined one is a
            // malformed input record.
            const auto health = execution_health_from(in.execution_health);
            if (!health) {
                ReplayFailure failure = fail(ReplayError::MALFORMED_PAYLOAD, input_number);
                failure.journal_failure =
                    audit::JournalFailure{audit::JournalError::MALFORMED_RECORD, input_number, 0};
                return failure;
            }
            const rms::RiskInputs inputs{
                in.intent,
                in.market,
                in.position,
                in.working_buy_quantity,
                in.working_sell_quantity,
                in.open_order_count,
                in.unresolved_order_count,
                std::span<const d::OrderId>{in.live_client_order_ids},
                in.gross_exposure,
                in.net_exposure,
                in.daily_loss,
                in.drawdown,
                in.margin ? std::optional<rms::MarginView>{rms::MarginView{in.margin->available,
                                                                           in.margin->required}}
                          : std::nullopt,
                in.kill_switch_active,
                *in.kill_switch_epoch,
                *health,
                in.time_health,
            };
            const rms::RiskEvaluationResult result =
                engine->evaluate_order(inputs, in.trading_state);
            const std::optional<audit::JournalEntry> replayed = sink.take_last();
            const bool evaluated = (result.status == rms::EvaluationStatus::APPROVED ||
                                    result.status == rms::EvaluationStatus::REJECTED) &&
                                   result.journaled && result.decision && replayed;
            if (!evaluated) {
                return fail(ReplayError::EVALUATION_FAILED, number);
            }

            // Step 5: the decision record, byte for byte.
            if (replayed->type != rec.type || replayed->timestamp != rec.timestamp ||
                !(replayed->producer == rec.producer) || replayed->payload != rec.payload) {
                ReplayFailure failure = fail(ReplayError::DECISION_MISMATCH, number);
                failure.mismatch =
                    DecisionMismatch{number, rec.payload, replayed->payload,
                                     replayed->payload == rec.payload
                                         ? 0u
                                         : first_difference(rec.payload, replayed->payload)};
                return failure;
            }

            // The request: issued exactly for an approval, as recorded.
            const d::RiskDecision& decision = *result.decision;
            if (decision.is_approved()) {
                const bool request_ok =
                    result.request && recorded.client_order_id &&
                    result.request->client_order_id() == *recorded.client_order_id &&
                    result.request->decision_id() == decision.decision_id() &&
                    result.request->intent_id() == decision.intent_id() &&
                    result.request->terms() == decision.terms() &&
                    result.request->expires_at() == decision.expires_at() &&
                    result.request->header().produced_at() == rec.timestamp;
                if (!request_ok) {
                    return fail(ReplayError::REQUEST_MISMATCH, number);
                }
                high.contract(result.request->header());
                high.client_order_id =
                    std::max(high.client_order_id, result.request->client_order_id().value());
                approval_times.push_back(decision.decided_at());
                ++report.approvals;
            } else {
                if (result.request) {
                    return fail(ReplayError::REQUEST_MISMATCH, number);
                }
                ++report.rejections;
            }
            // The request, if any, is dropped here: it never leaves the harness.

            high.contract(decision.header());
            high.decision_id = std::max(high.decision_id, decision.decision_id().value());
            seen_intents.insert(recorded.intent_id.value());
            last_decision_time = decision.decided_at();
            hash_payload(recorded_digest, rec.payload);
            hash_payload(replayed_digest, replayed->payload);
            ++report.evaluations;
        }

        if (pending) {
            return fail(ReplayError::UNPAIRED_RECORD, records[*pending].sequence.value());
        }
        if (!engine || !loaded) {
            return fail(ReplayError::CONFIG_NOT_ACTIVATED);
        }

        // Step 6.
        const auto recorded_sum = recorded_digest.finish();
        const auto replayed_sum = replayed_digest.finish();
        if (!recorded_sum || !replayed_sum) {
            return fail(ReplayError::RESOURCE_EXHAUSTED);
        }
        if (!(*recorded_sum == *replayed_sum)) {
            return fail(ReplayError::DIGEST_MISMATCH);
        }
        report.recorded_decisions_digest = *recorded_sum;
        report.replayed_decisions_digest = *replayed_sum;

        // Reconstructed state (R4).
        ReconstructedRmsState& state = report.state;
        for (const std::uint64_t id : seen_intents) {
            state.seen_intent_ids.push_back(d::IntentId{id});
        }
        if (last_decision_time) {
            // Window (last - window, last]; if its start does not fit, keep all.
            const auto window_start = last_decision_time->checked_add(
                d::Duration{-loaded->config.order_rate_window->nanoseconds()});
            for (const d::Timestamp t : approval_times) {
                if (!window_start || t > *window_start) {
                    state.approvals_in_window.push_back(t);
                }
            }
            const auto contract = successor(high.contract_id);
            const auto sequence = successor(high.sequence);
            const auto decision_id = successor(high.decision_id);
            // Without an approval the client order counter is unknown.
            const auto client =
                report.approvals > 0u ? successor(high.client_order_id) : std::nullopt;
            if (contract && sequence && decision_id && client) {
                state.next_identity =
                    NextIdentity{decoded.identity.producer, d::ContractId{*contract},
                                 d::SequenceNumber{*sequence}, d::RiskDecisionId{*decision_id},
                                 d::OrderId{*client}};
            }
        }
        return report;
    } catch (...) {
        return fail(ReplayError::RESOURCE_EXHAUSTED);
    }
}

}  // namespace trading_platform::replay
