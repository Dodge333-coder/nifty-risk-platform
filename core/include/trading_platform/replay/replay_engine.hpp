#pragma once

// Deterministic replay of RMS decisions from the audit journal (TPLAT-022;
// component-boundaries.md section 4: "Replay must be bit-for-bit reproducible
// given the same journal, config version, and build"; trading-state-machine.md
// REPLAY rule; rms-invariants.md INV-02, INV-12).
//
// ReplayEngine::run() reads the whole journal through an injected
// JournalReader, re-evaluates every recorded RISK_EVALUATION_INPUT through a
// fresh rms::RiskEngine, and requires each recomputed RISK_DECISION record to
// equal the recorded one byte for byte. Nothing is written anywhere: the
// recomputed decisions go to an internal journal sink, and the recomputed
// execution requests are compared with the recorded decisions and dropped.
// They never leave run().
//
// Steps, each failing closed with the first problem found:
//
//   1. The build identity is well formed, the injected clock has no
//      auto-step, and the host TradingStateMachine is in REPLAY. The host is
//      only read; replay never applies an event to it (REPLAY ends only in
//      DISABLED, which is the caller's REPLAY_COMPLETE / REPLAY_ERROR).
//   2. The reader verifies the hash chain, and the records must end exactly
//      at the expected head (record count and last hash): a truncated journal,
//      a different last record, or records after the expected head are
//      JOURNAL_INVALID with JournalError::HEAD_MISMATCH. The expected head is
//      the trust anchor; the chain itself is not keyed.
//   3. Pass 1 decodes every CONFIG_LIFECYCLE, RISK_EVALUATION_INPUT, and
//      RISK_DECISION payload (MALFORMED_PAYLOAD) and derives the identity of
//      the original engine from the recorded decisions: its producer and its
//      first contract ID, sequence number, and decision ID (the first
//      decision's), and its first client order ID (the first approval's).
//      Version 1 decisions, which carry no client order ID, and decisions from
//      a second producer are UNSUPPORTED_RECORD. Without an approval the first
//      client order ID is unknown; that is IDENTITY_UNDETERMINED if any input
//      lists live client order IDs (RMS_DUPLICATE_ORDER would depend on it).
//   4. Pass 2 walks the records in order. The injected ManualClock is set to
//      each record's timestamp; a record earlier than the clock is
//      CLOCK_REGRESSION, so the caller starts the clock at or before the first
//      record. Every CLOCK_REGRESSION record (TPLAT-067) is first checked to
//      be well formed and paired with the record after it
//      (audit::check_time_order), else MALFORMED_PAYLOAD; it counts as another
//      record. If the record it covers is a config activation, an evaluation
//      input, or a decision, its time is not the clock reading RMS used, so
//      that record is CLOCK_REGRESSION. The accepted ACTIVATION record binds
//      the config: the supplied text must hash to its text SHA-256, load
//      (rms::parse_risk_config with the approval record rebuilt from the
//      journal) and activate at the record's time (rms::activate_risk_config),
//      and yield its config record and effective time; otherwise
//      CONFIG_MISMATCH or CONFIG_REJECTED. Only one activation is supported.
//      Each RISK_EVALUATION_INPUT must be followed by the RISK_DECISION for the
//      same intent (UNPAIRED_RECORD), and is re-evaluated when that decision is
//      reached, so the clock reading
//      is the decision's own time. The recorded trading state is passed to
//      RMS unchanged (PAPER or SHADOW for an approval; RMS never approves in
//      REPLAY).
//   5. The recomputed decision record (type, time, producer, payload) must
//      equal the recorded one (DECISION_MISMATCH reports the sequence number,
//      both payloads, and the first differing byte), and an approval must have
//      produced a request with the recorded client order ID and the
//      decision's IDs and terms (REQUEST_MISMATCH).
//   6. SHA-256 over every recorded decision payload, in journal order, each
//      preceded by its length (u32, little-endian), must equal the same digest
//      over the recomputed payloads (DIGEST_MISMATCH).
//
// Engine state (R4) is rebuilt by re-evaluating from sequence 1: the seen
// intent IDs (INV-12), the approvals in the rate window, and the ID counters
// of the replay engine follow the original's. The report also derives that
// state from the records (ReconstructedRmsState) for a successor engine.
//
// Records of other types are verified by the chain and the clock only. No
// I/O, no ambient time, no randomness; the journal and the clock are
// injected. Not thread-safe.

#include <trading_platform/audit/journal.hpp>
#include <trading_platform/domain/clock.hpp>
#include <trading_platform/domain/contracts.hpp>
#include <trading_platform/domain/primitives.hpp>
#include <trading_platform/domain/trading_state_machine.hpp>
#include <trading_platform/rms/config_loader.hpp>
#include <trading_platform/rms/risk_engine.hpp>

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace trading_platform::replay {

// ---------------------------------------------------------------------------
// Inputs
// ---------------------------------------------------------------------------

inline constexpr std::size_t max_build_field_bytes = 256;

// The build that performs the replay (R8). Recorded in the report only; the
// journal has no build record to compare it with. Each field is 1 to
// max_build_field_bytes bytes of printable ASCII (0x20-0x7E), supplied by the
// caller (for example from the capture_build_env manifest).
struct BuildIdentity {
    std::string source_sha;
    std::string compiler_id;

    friend bool operator==(const BuildIdentity&, const BuildIdentity&) = default;
};

struct ReplayRequest {
    // The trust anchor: the journal must end exactly here.
    audit::JournalHead expected_head;
    // The raw risk-config text that was activated.
    std::string_view config_text;
    BuildIdentity build;
};

// ---------------------------------------------------------------------------
// Failure
// ---------------------------------------------------------------------------

// Numeric values may be reported; never reuse them.
enum class ReplayError : std::uint8_t {
    INVALID_BUILD_IDENTITY = 0,  // A build field is empty, too long, or not printable.
    INVALID_CLOCK = 1,           // The injected ManualClock has an auto-step.
    NOT_IN_REPLAY = 2,           // The host TradingStateMachine is not in REPLAY.
    JOURNAL_INVALID = 3,         // Reader failure or head mismatch (journal_failure).
    MALFORMED_PAYLOAD = 4,       // A payload does not decode (journal_failure).
    UNSUPPORTED_RECORD = 5,      // v1 decision, second producer, or second activation.
    IDENTITY_UNDETERMINED = 6,   // The first client order ID is unknown and matters.
    CLOCK_REGRESSION = 7,        // A record is earlier than the clock, or clamped (RMS).
    CONFIG_NOT_ACTIVATED = 8,    // No accepted activation before an input, or none at all.
    CONFIG_MISMATCH = 9,         // The text or its config differs from the journal.
    CONFIG_REJECTED = 10,        // The loader refuses the text (config_failure).
    UNPAIRED_RECORD = 11,        // An input without its decision, or the reverse.
    EVALUATION_FAILED = 12,      // RMS could not journal or form a decision.
    DECISION_MISMATCH = 13,      // A recomputed decision differs (mismatch).
    REQUEST_MISMATCH = 14,       // A recomputed request differs from the decision.
    DIGEST_MISMATCH = 15,        // The decision digests differ.
    RESOURCE_EXHAUSTED = 16,
};

constexpr std::string_view to_string(ReplayError v) noexcept
{
    switch (v) {
    case ReplayError::INVALID_BUILD_IDENTITY:
        return "INVALID_BUILD_IDENTITY";
    case ReplayError::INVALID_CLOCK:
        return "INVALID_CLOCK";
    case ReplayError::NOT_IN_REPLAY:
        return "NOT_IN_REPLAY";
    case ReplayError::JOURNAL_INVALID:
        return "JOURNAL_INVALID";
    case ReplayError::MALFORMED_PAYLOAD:
        return "MALFORMED_PAYLOAD";
    case ReplayError::UNSUPPORTED_RECORD:
        return "UNSUPPORTED_RECORD";
    case ReplayError::IDENTITY_UNDETERMINED:
        return "IDENTITY_UNDETERMINED";
    case ReplayError::CLOCK_REGRESSION:
        return "CLOCK_REGRESSION";
    case ReplayError::CONFIG_NOT_ACTIVATED:
        return "CONFIG_NOT_ACTIVATED";
    case ReplayError::CONFIG_MISMATCH:
        return "CONFIG_MISMATCH";
    case ReplayError::CONFIG_REJECTED:
        return "CONFIG_REJECTED";
    case ReplayError::UNPAIRED_RECORD:
        return "UNPAIRED_RECORD";
    case ReplayError::EVALUATION_FAILED:
        return "EVALUATION_FAILED";
    case ReplayError::DECISION_MISMATCH:
        return "DECISION_MISMATCH";
    case ReplayError::REQUEST_MISMATCH:
        return "REQUEST_MISMATCH";
    case ReplayError::DIGEST_MISMATCH:
        return "DIGEST_MISMATCH";
    case ReplayError::RESOURCE_EXHAUSTED:
        return "RESOURCE_EXHAUSTED";
    }
    return "INVALID";
}

// The first recorded decision that the recomputed one does not reproduce.
struct DecisionMismatch {
    std::uint64_t record_number;  // Sequence number of the recorded RISK_DECISION.
    std::vector<std::uint8_t> recorded_payload;
    std::vector<std::uint8_t> replayed_payload;
    // Offset of the first differing payload byte; the shorter length if one
    // payload is a prefix of the other; 0 if only type, time, or producer differ.
    std::size_t first_differing_byte;

    friend bool operator==(const DecisionMismatch&, const DecisionMismatch&) = default;
};

struct ReplayFailure {
    ReplayError error;
    // 1-based sequence number of the record concerned; 0 if none.
    std::uint64_t record_number;
    std::optional<audit::JournalFailure> journal_failure;  // JOURNAL_INVALID, MALFORMED_PAYLOAD
    std::optional<rms::ConfigLoadFailure> config_failure;  // CONFIG_REJECTED
    std::optional<DecisionMismatch> mismatch;              // DECISION_MISMATCH

    friend bool operator==(const ReplayFailure&, const ReplayFailure&) = default;
};

// ---------------------------------------------------------------------------
// Report
// ---------------------------------------------------------------------------

// ID counters for an engine that continues after the replayed journal: each
// is the largest value used plus one (contract IDs and sequence numbers of
// decisions and of their requests, decision IDs, client order IDs).
struct NextIdentity {
    domain::ProducerId producer;
    domain::ContractId contract_id;
    domain::SequenceNumber sequence;
    domain::RiskDecisionId decision_id;
    domain::OrderId client_order_id;

    rms::EngineIdentity engine_identity() const noexcept
    {
        return rms::EngineIdentity{producer, contract_id, sequence, decision_id, client_order_id};
    }

    friend bool operator==(const NextIdentity&, const NextIdentity&) = default;
};

// RMS state derived from the recorded decisions (R4).
struct ReconstructedRmsState {
    // Every evaluated intent ID, ascending (INV-12, RMS_DUPLICATE_INTENT).
    std::vector<domain::IntentId> seen_intent_ids;
    // Approval times in (last decision time - order_rate_window, last decision
    // time], in journal order (RMS_ORDER_RATE).
    std::vector<domain::Timestamp> approvals_in_window;
    // Absent when the journal holds no approval (the client order ID counter
    // is then unknown) or a counter is exhausted.
    std::optional<NextIdentity> next_identity;

    friend bool operator==(const ReconstructedRmsState&, const ReconstructedRmsState&) = default;
};

struct ReplayReport {
    BuildIdentity build;
    audit::JournalHead head;
    domain::ConfigRecord config;
    std::uint64_t records;      // All records read.
    std::uint64_t evaluations;  // Inputs re-evaluated (one decision each).
    std::uint64_t approvals;
    std::uint64_t rejections;
    std::uint64_t other_records;  // Records neither re-evaluated nor paired.
    domain::Sha256Digest recorded_decisions_digest;
    domain::Sha256Digest replayed_decisions_digest;
    std::optional<domain::Timestamp> last_record_time;
    ReconstructedRmsState state;

    friend bool operator==(const ReplayReport&, const ReplayReport&) = default;
};

// Either a report or a failure. Reading the wrong alternative is a
// programming error and aborts in every build mode; check has_value() first.
class [[nodiscard]] ReplayResult {
  public:
    ReplayResult(ReplayReport report) : state_{std::move(report)} {}
    ReplayResult(ReplayFailure failure) : state_{std::move(failure)} {}

    bool has_value() const noexcept { return std::holds_alternative<ReplayReport>(state_); }

    const ReplayReport& value() const
    {
        const ReplayReport* v = std::get_if<ReplayReport>(&state_);
        if (v == nullptr) {
            std::abort();
        }
        return *v;
    }

    const ReplayFailure& failure() const
    {
        const ReplayFailure* f = std::get_if<ReplayFailure>(&state_);
        if (f == nullptr) {
            std::abort();
        }
        return *f;
    }

  private:
    std::variant<ReplayReport, ReplayFailure> state_;
};

// ---------------------------------------------------------------------------
// ReplayEngine
// ---------------------------------------------------------------------------

class ReplayEngine {
  public:
    // Keeps references to all three, which must outlive the engine.
    ReplayEngine(const audit::JournalReader& journal, domain::ManualClock& clock,
                 const domain::TradingStateMachine& host) noexcept
        : journal_{journal}, clock_{clock}, host_{host}
    {
    }

    ReplayEngine(const ReplayEngine&) = delete;
    ReplayEngine& operator=(const ReplayEngine&) = delete;
    ReplayEngine(ReplayEngine&&) = delete;
    ReplayEngine& operator=(ReplayEngine&&) = delete;
    ~ReplayEngine() = default;

    // Replays the whole journal; see the header comment. Moves the clock.
    // Never throws.
    [[nodiscard]] ReplayResult run(const ReplayRequest& request) noexcept;

  private:
    const audit::JournalReader& journal_;
    domain::ManualClock& clock_;
    const domain::TradingStateMachine& host_;
};

}  // namespace trading_platform::replay
