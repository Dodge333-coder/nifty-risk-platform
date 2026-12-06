#pragma once

// Append-only, hash-chained audit journal: record format, verification, and
// the writer/reader ports (TPLAT-014; component-boundaries.md sections 1 and
// 4; build-and-reproducibility.md section 8.2 rule 5).
//
// Record layout (integers little-endian, fixed width):
//
//   offset  size  field
//   0       4     magic "TPJ1"
//   4       4     body length (u32) = 61 + payload length
//   8       8     sequence number (u64)          -+
//   16      8     timestamp (i64, ns since epoch) |
//   24      8     producer ID (u64)               | body: the input to
//   32      1     event type (u8, AuditEventType) | SHA-256
//   33      4     payload length (u32)            |
//   37      n     payload bytes                   |
//   37+n    32    previous record hash           -+
//   69+n    32    record hash = SHA-256(body)
//
// So the record hash is SHA-256(sequence || timestamp || producer || type ||
// payload length || payload || previous hash). The payload length is hashed
// so that every body has exactly one reading. The first record has sequence 1
// and links to the all-zero genesis hash; every later record has the next
// sequence number and the hash of the record before it.
//
// verify_journal() reads records from the first byte and fails closed at the
// first problem:
//
//   TRUNCATED_RECORD  the data ends inside a record (torn write)
//   MALFORMED_RECORD  bad magic or length, payload length inconsistent with
//                     the body, undefined event type, or producer ID zero
//   CORRUPTED_CHAIN   the record hash does not match the body, or the
//                     previous hash does not match the preceding record
//                     (zero for the first record)
//   SEQUENCE_GAP      the sequence number is not 1 for the first record or
//                     not previous + 1 after it: a missing, repeated, or
//                     reordered record
//   HEAD_MISMATCH     every record verifies, but the expected head record
//                     is absent or has a different hash
//
// The record hash is checked before any body field is interpreted, so a
// change to any byte of a body or of a stored hash is CORRUPTED_CHAIN; a change
// to the magic or the body length fails as MALFORMED_RECORD, TRUNCATED_RECORD,
// or CORRUPTED_CHAIN. The chain is not
// keyed: removing whole records from the end, or rewriting every record from
// some point on, cannot be detected from the data alone. Callers that know the
// head (record count and last hash) pass it as `expected`. verify_journal()
// does not check timestamp order, so journals written before TPLAT-067 (which
// may go backward after a clock jump) still verify; the TPLAT-011 monitor owns
// time reliability.
//
// Monotonic record time (TPLAT-067): a JournalWriter never stores a record
// whose time is lower than the previous record's. When an entry's time is
// lower, the writer stores a CLOCK_REGRESSION record (the evidence: the time
// the caller gave and the time used) and then the entry, both at the previous
// record's time; see time_ordered_entries(). Nothing is hidden and nothing is
// dropped; the jump itself still fails closed through the time monitor.
//
// A JournalWriter makes each record durable before append() returns it. Any
// append that does not return a record halts the writer: it writes nothing
// more, and every later append fails with JOURNAL_HALTED. The caller must then
// fail closed with fail_closed_cause() (INV-14; trading-state-machine.md
// section 3). Writers never retry.
//
// No I/O and no clock reads here: timestamps come from the caller's injected
// Clock. File storage is adapters/file_journal.hpp (adapter_file_journal).

#include <trading_platform/domain/clock.hpp>
#include <trading_platform/domain/contracts.hpp>
#include <trading_platform/domain/order_state_machine.hpp>
#include <trading_platform/domain/primitives.hpp>
#include <trading_platform/domain/trading_state_machine.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace trading_platform::audit {

// ---------------------------------------------------------------------------
// Format constants
// ---------------------------------------------------------------------------

inline constexpr std::array<std::uint8_t, 4> record_magic{'T', 'P', 'J', '1'};
inline constexpr std::size_t record_prefix_bytes = 8;  // Magic and body length.
inline constexpr std::size_t body_fixed_bytes = 61;    // Body without the payload.
inline constexpr std::size_t record_hash_bytes = domain::Sha256Digest::size;
inline constexpr std::size_t record_overhead_bytes =
    record_prefix_bytes + body_fixed_bytes + record_hash_bytes;
inline constexpr std::size_t max_payload_bytes = std::size_t{1} << 20;  // 1 MiB.

// True for the enumerators of AuditEventType; false for any other value.
constexpr bool is_defined(domain::AuditEventType type) noexcept
{
    using T = domain::AuditEventType;
    switch (type) {
    case T::MARKET_EVENT:
    case T::MARKET_STATE:
    case T::STRATEGY_INTENT:
    case T::ORDER_INTENT:
    case T::RISK_DECISION:
    case T::EXECUTION_REQUEST:
    case T::ORDER_EVENT:
    case T::POSITION_SNAPSHOT:
    case T::RECONCILIATION_RESULT:
    case T::TRADING_STATE_TRANSITION:
    case T::ORDER_STATE_TRANSITION:
    case T::INVALID_TRANSITION:
    case T::CONFIG_LIFECYCLE:
    case T::OPERATOR_ACTION:
    case T::ALERT:
    case T::RISK_EVALUATION_INPUT:
    case T::BLOCKED_BY_KILL_SWITCH:
    case T::DUPLICATE_SUPPRESSED:
    case T::CLOCK_REGRESSION:
        return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Errors and results
// ---------------------------------------------------------------------------

// Numeric values may be journaled or reported; never reuse them.
enum class JournalError : std::uint8_t {
    INVALID_ENTRY = 0,       // Producer ID zero, undefined type, or payload too large.
    SEQUENCE_EXHAUSTED = 1,  // The next sequence number would exceed 2^64 - 1.
    OPEN_FAILED = 2,         // Storage could not be opened for appending.
    WRITE_FAILED = 3,        // Write error, short write, or disk full.
    SYNC_FAILED = 4,         // The record could not be made durable.
    READ_FAILED = 5,         // Storage could not be read back.
    JOURNAL_HALTED = 6,      // An earlier append failed; nothing more is written.
    RESOURCE_EXHAUSTED = 7,  // Memory allocation failed.
    MALFORMED_RECORD = 8,
    TRUNCATED_RECORD = 9,
    CORRUPTED_CHAIN = 10,
    SEQUENCE_GAP = 11,
    HEAD_MISMATCH = 12,
};

constexpr std::string_view to_string(JournalError v) noexcept
{
    switch (v) {
    case JournalError::INVALID_ENTRY:
        return "INVALID_ENTRY";
    case JournalError::SEQUENCE_EXHAUSTED:
        return "SEQUENCE_EXHAUSTED";
    case JournalError::OPEN_FAILED:
        return "OPEN_FAILED";
    case JournalError::WRITE_FAILED:
        return "WRITE_FAILED";
    case JournalError::SYNC_FAILED:
        return "SYNC_FAILED";
    case JournalError::READ_FAILED:
        return "READ_FAILED";
    case JournalError::JOURNAL_HALTED:
        return "JOURNAL_HALTED";
    case JournalError::RESOURCE_EXHAUSTED:
        return "RESOURCE_EXHAUSTED";
    case JournalError::MALFORMED_RECORD:
        return "MALFORMED_RECORD";
    case JournalError::TRUNCATED_RECORD:
        return "TRUNCATED_RECORD";
    case JournalError::CORRUPTED_CHAIN:
        return "CORRUPTED_CHAIN";
    case JournalError::SEQUENCE_GAP:
        return "SEQUENCE_GAP";
    case JournalError::HEAD_MISMATCH:
        return "HEAD_MISMATCH";
    }
    return "INVALID";
}

// What failed and where. record_number is the 1-based sequence number of the
// record concerned (0 if none); byte_offset is the offset of that record's
// first byte when reading, and 0 when writing.
struct JournalFailure {
    JournalError error;
    std::uint64_t record_number;
    std::uint64_t byte_offset;

    friend constexpr bool operator==(const JournalFailure&, const JournalFailure&) = default;
};

// The trading-state-machine cause for a journal failure (section 3: audit
// journal write failure -> HALTED). Whether a failure is persistent
// (JOURNAL_WRITE_FAILURE_PERSISTENT -> DISABLED) is the caller's decision.
constexpr domain::FailClosedCause fail_closed_cause(const JournalFailure&) noexcept
{
    return domain::FailClosedCause::JOURNAL_WRITE_FAILURE;
}

// Either a value or a JournalFailure. Reading the wrong alternative is a
// programming error and aborts in every build mode; check has_value() first.
template <typename T> class [[nodiscard]] JournalResult {
  public:
    JournalResult(T value) : state_{std::move(value)} {}
    JournalResult(JournalFailure failure) noexcept : state_{failure} {}

    bool has_value() const noexcept { return std::holds_alternative<T>(state_); }

    const T& value() const&
    {
        const T* v = std::get_if<T>(&state_);
        if (v == nullptr) {
            std::abort();
        }
        return *v;
    }

    T& value() &
    {
        T* v = std::get_if<T>(&state_);
        if (v == nullptr) {
            std::abort();
        }
        return *v;
    }

    T value() &&
    {
        T* v = std::get_if<T>(&state_);
        if (v == nullptr) {
            std::abort();
        }
        return std::move(*v);
    }

    const JournalFailure& failure() const
    {
        const JournalFailure* f = std::get_if<JournalFailure>(&state_);
        if (f == nullptr) {
            std::abort();
        }
        return *f;
    }

  private:
    std::variant<T, JournalFailure> state_;
};

// ---------------------------------------------------------------------------
// Records
// ---------------------------------------------------------------------------

// What a caller asks to journal. The timestamp comes from an injected Clock.
struct JournalEntry {
    domain::Timestamp timestamp;
    domain::ProducerId producer;
    domain::AuditEventType type;
    std::vector<std::uint8_t> payload;

    friend bool operator==(const JournalEntry&, const JournalEntry&) = default;
};

// One record as stored and as read back.
struct JournalRecord {
    domain::SequenceNumber sequence;
    domain::Timestamp timestamp;
    domain::ProducerId producer;
    domain::AuditEventType type;
    std::vector<std::uint8_t> payload;
    domain::Sha256Digest previous_hash;
    domain::Sha256Digest record_hash;

    friend bool operator==(const JournalRecord&, const JournalRecord&) = default;
};

// The end of a chain: how many records it holds and the last record's hash
// (the genesis hash when empty).
struct JournalHead {
    std::uint64_t record_count;
    domain::Sha256Digest last_hash;

    static constexpr JournalHead genesis() noexcept
    {
        return JournalHead{0, domain::Sha256Digest::zero()};
    }

    friend constexpr bool operator==(const JournalHead&, const JournalHead&) = default;
};

// A record and its bytes, ready to be appended after the head it was built on.
struct EncodedRecord {
    JournalRecord record;
    std::vector<std::uint8_t> bytes;
    JournalHead head_after;
};

// Builds the record that follows `head`. Fails with INVALID_ENTRY,
// SEQUENCE_EXHAUSTED, or RESOURCE_EXHAUSTED. Pure: nothing is written.
[[nodiscard]] JournalResult<EncodedRecord> encode_next_record(const JournalHead& head,
                                                              const JournalEntry& entry) noexcept;

// Parses and verifies a whole journal (see the header comment). If `expected`
// is given, the journal must contain that head record.
[[nodiscard]] JournalResult<std::vector<JournalRecord>>
verify_journal(std::span<const std::uint8_t> bytes,
               std::optional<JournalHead> expected = std::nullopt) noexcept;

// Head after the given records (genesis if empty). The records are assumed to
// come from verify_journal().
[[nodiscard]] JournalHead head_of(const std::vector<JournalRecord>& records) noexcept;

// ---------------------------------------------------------------------------
// RiskDecision payload (TPLAT-020, TPLAT-022)
// ---------------------------------------------------------------------------

// Payload of a RISK_DECISION record (INV-01, INV-04, INV-14). Integers are
// little-endian and fixed width; there is exactly one encoding per decision.
//
//   size  field
//   1     payload format version (1 or 2; encoders write
//         risk_decision_format_version)
//   8     contract ID (u64)
//   8     producer ID (u64)
//   8     sequence number (u64)
//   8     produced at (i64, ns since epoch)
//   8     decision ID (u64)
//   8     intent ID (u64)
//   1     decision type (u8, RiskDecisionType)
//   1     primary code present (0 or 1)
//   1     primary code (u8, RejectionCode; 0 when absent)
//   1     secondary code count k (u8)
//   k     secondary codes (u8 each, in decision order)
//   1     config record present (0 or 1)
//   if present:
//     1   config version length v (u8)
//     v   config version (ASCII)
//     32  config checksum
//   8     decided at (i64)
//   8     expires at (i64)
//   8     instrument ID (u64)
//   8     strategy ID (u64)
//   1     side (u8)
//   8     quantity (i64)
//   1     order type (u8)
//   1     limit price present (0 or 1)
//   8     limit price in 0.0001 units (i64; 0 when absent)
//   1     time in force (u8)
//   version 2 only:
//   1     client order ID present (0 or 1)
//   8     client order ID (u64; 0 when absent)
//
// Version 2 adds the client order ID that the ExecutionRequest of an APPROVED
// decision carries. RMS writes the decision before it issues the request
// (INV-14), so the ID is the one the request will be issued with. It is
// present exactly when the decision is APPROVED. Version 1 records (written
// before TPLAT-022) are still decoded; they carry no client order ID.
inline constexpr std::uint8_t risk_decision_format_version = 2;

// The payload above, format version 2. `client_order_id` must be present, and
// valid, exactly when the decision is APPROVED. Fails with INVALID_ENTRY if
// that rule is broken or a field cannot be encoded (more than 255 secondary
// codes), or RESOURCE_EXHAUSTED. Pure.
[[nodiscard]] JournalResult<std::vector<std::uint8_t>>
encode_risk_decision(const domain::RiskDecision& decision,
                     std::optional<domain::OrderId> client_order_id) noexcept;

// The journal entry for a decision: its producer, its decision time, type
// RISK_DECISION, and the payload above. Pure.
[[nodiscard]] JournalResult<JournalEntry>
risk_decision_entry(const domain::RiskDecision& decision,
                    std::optional<domain::OrderId> client_order_id) noexcept;

// A RISK_DECISION payload read back, field by field. Enumerations hold
// defined values; nothing else about the decision is judged here (replay
// compares it with a recomputed decision).
struct RiskDecisionRecord {
    std::uint8_t format_version;  // 1 or 2.
    domain::ContractId contract_id;
    domain::ProducerId producer;
    domain::SequenceNumber sequence;
    domain::Timestamp produced_at;
    domain::RiskDecisionId decision_id;
    domain::IntentId intent_id;
    domain::RiskDecisionType type;
    std::optional<domain::RejectionCode> primary_code;
    std::vector<domain::RejectionCode> secondary_codes;
    std::optional<domain::ConfigRecord> config;
    domain::Timestamp decided_at;
    domain::Timestamp expires_at;
    domain::InstrumentId instrument;
    domain::StrategyId strategy;
    domain::Side side;
    domain::Quantity quantity;
    domain::OrderType order_type;
    std::optional<domain::Price> limit_price;
    domain::TimeInForce time_in_force;
    std::optional<domain::OrderId> client_order_id;  // Version 2, APPROVED only.

    friend bool operator==(const RiskDecisionRecord&, const RiskDecisionRecord&) = default;
};

// Reads a version 1 or version 2 payload. Fails closed with MALFORMED_RECORD
// (record_number and byte_offset 0) on any other version, a short or overlong
// payload, a presence flag other than 0 or 1, a non-zero value behind an
// absent flag, an undefined enumeration value, a config version that is not
// a valid ConfigVersion, or a client order ID that is zero or present on a
// REJECTED decision; RESOURCE_EXHAUSTED if memory runs out. Pure.
[[nodiscard]] JournalResult<RiskDecisionRecord>
decode_risk_decision(std::span<const std::uint8_t> payload) noexcept;

// ---------------------------------------------------------------------------
// Config lifecycle payload (TPLAT-021)
// ---------------------------------------------------------------------------

// Which step of bringing a risk config into use a CONFIG_LIFECYCLE record
// describes (risk-limit-schema.md section 1, "Audited"). Numeric values are
// journaled; never change or reuse them.
enum class ConfigLifecycleStage : std::uint8_t {
    LOAD = 0,        // The text was read and its syntax checked.
    VALIDATION = 1,  // Fields, bounds, checksum, and approval were checked.
    ACTIVATION = 2,  // The config was activated at a clock reading.
};

constexpr std::string_view to_string(ConfigLifecycleStage v) noexcept
{
    switch (v) {
    case ConfigLifecycleStage::LOAD:
        return "LOAD";
    case ConfigLifecycleStage::VALIDATION:
        return "VALIDATION";
    case ConfigLifecycleStage::ACTIVATION:
        return "ACTIVATION";
    }
    return "INVALID";
}

enum class ConfigLifecycleOutcome : std::uint8_t {
    ACCEPTED = 0,
    REJECTED = 1,
};

constexpr std::string_view to_string(ConfigLifecycleOutcome v) noexcept
{
    switch (v) {
    case ConfigLifecycleOutcome::ACCEPTED:
        return "ACCEPTED";
    case ConfigLifecycleOutcome::REJECTED:
        return "REJECTED";
    }
    return "INVALID";
}

// One CONFIG_LIFECYCLE event. The reason and key codes are the loader's
// (rms::ConfigLoadError, rms::ConfigKey); audit_api stores them as numbers
// because it cannot depend on rms.
struct ConfigLifecycleRecord {
    ConfigLifecycleStage stage;
    ConfigLifecycleOutcome outcome;
    std::optional<std::uint8_t> reason;  // Present exactly when REJECTED.
    std::optional<std::uint8_t> key;     // The config key concerned, if any.
    std::uint32_t line;                  // 1-based text line concerned; 0 if none.
    domain::Sha256Digest text_sha256;    // SHA-256 of the raw config text.
    // Version and canonical checksum of the parsed config, once known.
    std::optional<domain::ConfigRecord> config;
    std::optional<domain::Timestamp> effective_from;
    // The approval record presented with the text.
    domain::ConfigVersion approved_version;
    domain::Sha256Digest approved_checksum;
    std::string change_record_id;
    std::string author;
    std::string approver;
    domain::Timestamp approved_at;

    friend bool operator==(const ConfigLifecycleRecord&, const ConfigLifecycleRecord&) = default;
};

// Payload of a CONFIG_LIFECYCLE record. Integers are little-endian and fixed
// width; there is exactly one encoding per record.
//
//   size  field
//   1     payload format version (config_lifecycle_format_version)
//   1     stage (u8, ConfigLifecycleStage)
//   1     outcome (u8, ConfigLifecycleOutcome)
//   1     reason present (0 or 1)
//   1     reason (u8; 0 when absent)
//   1     key present (0 or 1)
//   1     key (u8; 0 when absent)
//   4     line (u32)
//   32    text SHA-256
//   1     config record present (0 or 1)
//   if present:
//     1   config version length v (u8)
//     v   config version (ASCII)
//     32  config checksum
//   1     effective from present (0 or 1)
//   8     effective from (i64, ns since epoch; 0 when absent)
//   1     approved version length a (u8)
//   a     approved version (ASCII)
//   32    approved checksum
//   1     change record ID length c (u8)
//   c     change record ID
//   1     author length u (u8)
//   u     author
//   1     approver length p (u8)
//   p     approver
//   8     approved at (i64)
inline constexpr std::uint8_t config_lifecycle_format_version = 1;

// The payload above. Fails with INVALID_ENTRY for an undefined stage or
// outcome, a reason that is present when ACCEPTED or absent when REJECTED, or
// a text field longer than 255 bytes; or RESOURCE_EXHAUSTED. Pure.
[[nodiscard]] JournalResult<std::vector<std::uint8_t>>
encode_config_lifecycle(const ConfigLifecycleRecord& record) noexcept;

// The journal entry for a lifecycle event: the given time (from the caller's
// injected Clock) and producer, type CONFIG_LIFECYCLE, and the payload above.
// Pure.
[[nodiscard]] JournalResult<JournalEntry>
config_lifecycle_entry(const ConfigLifecycleRecord& record, domain::Timestamp at,
                       domain::ProducerId producer) noexcept;

// Reads the payload above back (TPLAT-022). Fails closed with
// MALFORMED_RECORD (record_number and byte_offset 0) on another format
// version, a short or overlong payload, an undefined stage or outcome, a
// presence flag other than 0 or 1, a non-zero value behind an absent flag, a
// reason inconsistent with the outcome, or a version string that is not a
// valid ConfigVersion; RESOURCE_EXHAUSTED if memory runs out. Pure.
[[nodiscard]] JournalResult<ConfigLifecycleRecord>
decode_config_lifecycle(std::span<const std::uint8_t> payload) noexcept;

// ---------------------------------------------------------------------------
// Risk evaluation input payload (TPLAT-022)
// ---------------------------------------------------------------------------

// Margin for one order as RMS saw it (rms::MarginView).
struct MarginRecord {
    domain::Money available;
    domain::Money required;

    friend bool operator==(const MarginRecord&, const MarginRecord&) = default;
};

// Everything RMS evaluated one intent against (INV-02: intent, state
// snapshot, config version, clock reading): the fields of rms::RiskInputs and
// the trading state passed to RiskEngine::evaluate_order(). The config is
// identified by the CONFIG_LIFECYCLE records and the clock reading by the
// decision itself. Journaled before the decision, so that replay can
// re-evaluate it (component-boundaries.md section 4). execution_health is the
// rms::ExecutionHealth value, stored as a number because audit_api cannot
// depend on rms.
struct RiskEvaluationInputRecord {
    domain::ReachableTradingState trading_state;
    domain::OrderIntent intent;
    domain::MarketState market;
    domain::PositionSnapshot position;
    domain::Quantity working_buy_quantity;
    domain::Quantity working_sell_quantity;
    std::uint32_t open_order_count;
    std::uint32_t unresolved_order_count;
    std::vector<domain::OrderId> live_client_order_ids;
    domain::Money gross_exposure;
    domain::Money net_exposure;
    domain::Money daily_loss;
    domain::Money drawdown;
    std::optional<MarginRecord> margin;
    bool kill_switch_active;
    // rms::RiskInputs::kill_switch_epoch as RMS saw it (zero included).
    // Required when encoding; absent only in a version 1 payload, which
    // predates it (TPLAT-052).
    std::optional<domain::KillSwitchEpoch> kill_switch_epoch;
    std::uint8_t execution_health;
    domain::TimeHealth time_health;

    friend bool operator==(const RiskEvaluationInputRecord&,
                           const RiskEvaluationInputRecord&) = default;
};

// Payload of a RISK_EVALUATION_INPUT record. Integers are little-endian and
// fixed width (i64 as the two's-complement bit pattern); a header is contract
// ID, producer ID, sequence number (u64 each), and produced-at (i64). There is
// exactly one encoding per record.
//
//   size  field
//   1     payload format version (risk_evaluation_input_format_version)
//   1     trading state (u8, ReachableTradingState)
//   32    intent header
//   8     intent ID (u64)
//   8     instrument ID (u64)
//   8     strategy ID (u64)
//   1     side (u8)
//   8     quantity (i64)
//   1     order type (u8)
//   1     limit price present (0 or 1)
//   8     limit price in 0.0001 units (i64; 0 when absent)
//   1     time in force (u8)
//   32    market state header
//   8     market instrument ID (u64)
//   1     last valid price present (0 or 1)
//   8     last valid price (i64; 0 when absent)
//   8     as of (i64)
//   8     age (i64, ns)
//   1     price valid (0 or 1)
//   1     in sequence (0 or 1)
//   1     not crossed (0 or 1)
//   32    position snapshot header
//   8     position instrument ID (u64)
//   1     position source (u8)
//   8     net position (i64)
//   4     snapshot open order count (u32)
//   8     realized P&L (i64)
//   8     unrealized P&L (i64)
//   8     position as of (i64)
//   8     working buy quantity (i64)
//   8     working sell quantity (i64)
//   4     open order count (u32)
//   4     unresolved order count (u32)
//   4     live client order ID count n (u32)
//   8n    live client order IDs (u64 each, in the given order)
//   8     gross exposure (i64)
//   8     net exposure (i64)
//   8     daily loss (i64)
//   8     drawdown (i64)
//   1     margin present (0 or 1)
//   8     margin available (i64; 0 when absent)
//   8     margin required (i64; 0 when absent)
//   1     kill switch active (0 or 1)
//   1     execution health (u8)
//   1     time health (u8, TimeHealth)
//   8     kill switch epoch (u64; may be 0)
//
// Version 2 (TPLAT-052) adds the kill-switch latch epoch at the end. Version 1
// records (written before TPLAT-052) are still decoded, without an epoch;
// replay refuses them (UNSUPPORTED_RECORD), because RMS now judges the epoch.
inline constexpr std::uint8_t risk_evaluation_input_format_version = 2;

// The payload above, format version 2. Fails with INVALID_ENTRY for an
// undefined trading state, time health, or position source, an absent kill
// switch epoch, or when the payload would exceed max_payload_bytes; or
// RESOURCE_EXHAUSTED. Pure.
[[nodiscard]] JournalResult<std::vector<std::uint8_t>>
encode_risk_evaluation_input(const RiskEvaluationInputRecord& record) noexcept;

// Reads a version 1 or version 2 payload back (version 1 without an epoch).
// The intent, market state, and position are rebuilt through their validating
// factories. Fails closed with MALFORMED_RECORD (record_number and byte_offset
// 0) on another format version, a short or overlong payload, a flag other than 0 or 1, a non-zero
// value behind an absent flag, an undefined enumeration value, or a contract
// its factory refuses; RESOURCE_EXHAUSTED if memory runs out. Pure.
[[nodiscard]] JournalResult<RiskEvaluationInputRecord>
decode_risk_evaluation_input(std::span<const std::uint8_t> payload) noexcept;

// The journal entry for an evaluation input: the given time (from the
// caller's injected Clock) and producer, type RISK_EVALUATION_INPUT, and the
// payload above. Pure.
[[nodiscard]] JournalResult<JournalEntry>
risk_evaluation_input_entry(const RiskEvaluationInputRecord& record, domain::Timestamp at,
                            domain::ProducerId producer) noexcept;

// ---------------------------------------------------------------------------
// Order event, order transition, and duplicate payloads (TPLAT-053)
// ---------------------------------------------------------------------------

// Payload of an ORDER_EVENT record: one domain::OrderEvent exactly as
// received from the execution port, before de-duplication (ADR-0003 D4).
// Integers are little-endian and fixed width (i64 as the two's-complement bit
// pattern); a header is contract ID, producer ID, sequence number (u64 each),
// and produced-at (i64). There is exactly one encoding per event.
//
//   size  field
//   1     payload format version (order_event_record_format_version)
//   32    event header
//   8     client order ID (u64)
//   1     external order ID present (0 or 1)
//   1     external order ID length e (u8; 0 when absent)
//   e     external order ID (ASCII)
//   1     event type (u8, OrderEventType)
//   8     fill quantity (i64)
//   1     fill price present (0 or 1)
//   8     fill price in 0.0001 units (i64; 0 when absent)
//   8     event time (i64, ns since epoch)
//   1     venue fill ID present (0 or 1)
//   1     venue fill ID length f (u8; 0 when absent)
//   f     venue fill ID (ASCII)
inline constexpr std::uint8_t order_event_record_format_version = 1;

// The payload above. Fails with INVALID_ENTRY for an undefined event type, or
// RESOURCE_EXHAUSTED. Pure.
[[nodiscard]] JournalResult<std::vector<std::uint8_t>>
encode_order_event_record(const domain::OrderEvent& event) noexcept;

// Reads the payload above back; the event is rebuilt through
// OrderEvent::create. Fails closed with MALFORMED_RECORD (record_number and
// byte_offset 0) on another format version, a short or overlong payload, a
// flag other than 0 or 1, a non-zero value behind an absent flag, an
// undefined event type, an identifier that is not a valid bounded string, or
// an event its factory refuses; RESOURCE_EXHAUSTED if memory runs out. Pure.
[[nodiscard]] JournalResult<domain::OrderEvent>
decode_order_event_record(std::span<const std::uint8_t> payload) noexcept;

// The journal entry for a received event: the given time (from the caller's
// injected Clock) and producer, type ORDER_EVENT, and the payload above. Pure.
[[nodiscard]] JournalResult<JournalEntry> order_event_entry(const domain::OrderEvent& event,
                                                            domain::Timestamp at,
                                                            domain::ProducerId producer) noexcept;

// Payload of an ORDER_STATE_TRANSITION or INVALID_TRANSITION record: one
// domain::OrderTransition (order-state-machine.md section 2; TPLAT-012).
//
//   size  field
//   1     payload format version (order_transition_format_version)
//   8     client order ID (u64)
//   1     from (u8, OrderState)
//   1     to (u8, OrderState)
//   1     input event (u8, OrderTransitionEvent)
//   8     input time (i64)
//   1     fill quantity present (0 or 1)
//   8     fill quantity (i64; 0 when absent)
//   1     reported filled present (0 or 1)
//   8     reported filled (i64; 0 when absent)
//   1     resolved state present (0 or 1)
//   1     resolved state (u8; 0 when absent)
//   1     outcome (u8, TransitionOutcome)
//   1     invalid reason present (0 or 1)
//   1     invalid reason (u8; 0 when absent)
//   8     cumulative filled (i64)
inline constexpr std::uint8_t order_transition_format_version = 1;
inline constexpr std::size_t order_transition_payload_bytes = 51;

// The payload above. Fails with INVALID_ENTRY for an undefined enumeration
// value, an invalid (zero) client order ID, or an invalid reason that is
// present exactly when the outcome is not INVALID; or RESOURCE_EXHAUSTED.
// Pure.
[[nodiscard]] JournalResult<std::vector<std::uint8_t>>
encode_order_transition(const domain::OrderTransition& transition) noexcept;

// Reads the payload above back; fails closed with MALFORMED_RECORD on any
// deviation from it or from the rules of encode_order_transition(), or
// RESOURCE_EXHAUSTED. Pure.
[[nodiscard]] JournalResult<domain::OrderTransition>
decode_order_transition(std::span<const std::uint8_t> payload) noexcept;

// The record type for a transition: INVALID_TRANSITION when the outcome is
// INVALID, ORDER_STATE_TRANSITION otherwise (APPLIED and LATE_FILL_ANOMALY).
constexpr domain::AuditEventType
order_transition_type(const domain::OrderTransition& transition) noexcept
{
    return transition.outcome == domain::TransitionOutcome::INVALID
               ? domain::AuditEventType::INVALID_TRANSITION
               : domain::AuditEventType::ORDER_STATE_TRANSITION;
}

// The journal entry for a transition: the given time and producer, the type
// above, and the payload above. Pure.
[[nodiscard]] JournalResult<JournalEntry>
order_transition_entry(const domain::OrderTransition& transition, domain::Timestamp at,
                       domain::ProducerId producer) noexcept;

// One fill that was not applied because its venue fill identifier had already
// been seen for the order (ADR-0003 D2, D4). `event_header` and `event_type`
// identify the suppressed event, which is journaled as ORDER_EVENT before
// this record.
struct DuplicateSuppressedRecord {
    domain::OrderId client_order_id;
    domain::VenueFillId venue_fill_id;
    domain::ContractHeader event_header;
    domain::OrderEventType event_type;
    domain::Timestamp at;  // When orchestration suppressed it.

    friend bool operator==(const DuplicateSuppressedRecord&,
                           const DuplicateSuppressedRecord&) = default;
};

// Payload of a DUPLICATE_SUPPRESSED record.
//
//   size  field
//   1     payload format version (duplicate_suppressed_format_version)
//   8     client order ID (u64)
//   1     venue fill ID length f (u8; 1..64)
//   f     venue fill ID (ASCII)
//   32    suppressed event header
//   1     suppressed event type (u8, OrderEventType; a fill)
//   8     at (i64)
inline constexpr std::uint8_t duplicate_suppressed_format_version = 1;

// The payload above. Fails with INVALID_ENTRY for a zero client order ID or
// an event type that is not a fill, or RESOURCE_EXHAUSTED. Pure.
[[nodiscard]] JournalResult<std::vector<std::uint8_t>>
encode_duplicate_suppressed(const DuplicateSuppressedRecord& record) noexcept;

// Reads the payload above back; fails closed with MALFORMED_RECORD on any
// deviation from it or from the rules of encode_duplicate_suppressed(), or
// RESOURCE_EXHAUSTED. Pure.
[[nodiscard]] JournalResult<DuplicateSuppressedRecord>
decode_duplicate_suppressed(std::span<const std::uint8_t> payload) noexcept;

// The journal entry for a suppressed duplicate: the given producer, the
// record's time, type DUPLICATE_SUPPRESSED, and the payload above. Pure.
[[nodiscard]] JournalResult<JournalEntry>
duplicate_suppressed_entry(const DuplicateSuppressedRecord& record,
                           domain::ProducerId producer) noexcept;

// ---------------------------------------------------------------------------
// Monotonic record time (TPLAT-067)
// ---------------------------------------------------------------------------

// The evidence a writer stores when an entry's time is lower than the previous
// record's. The record itself and the entry that follows it both carry
// `recorded_at`; `observed` is the time the caller gave (its clock reading).
struct ClockRegressionRecord {
    domain::Timestamp observed;
    domain::Timestamp recorded_at;      // Always later than `observed`.
    domain::AuditEventType entry_type;  // Type of the record that follows.

    friend bool operator==(const ClockRegressionRecord&, const ClockRegressionRecord&) = default;
};

// Payload of a CLOCK_REGRESSION record.
//
//   size  field
//   1     payload format version (clock_regression_format_version)
//   8     observed (i64, ns since epoch)
//   8     recorded at (i64, ns since epoch)
//   1     entry type (u8, AuditEventType; never CLOCK_REGRESSION)
inline constexpr std::uint8_t clock_regression_format_version = 1;
inline constexpr std::size_t clock_regression_payload_bytes = 18;

// The payload above. Fails with INVALID_ENTRY unless `observed` is earlier
// than `recorded_at` and the entry type is defined and not CLOCK_REGRESSION;
// or RESOURCE_EXHAUSTED. Pure.
[[nodiscard]] JournalResult<std::vector<std::uint8_t>>
encode_clock_regression(const ClockRegressionRecord& record) noexcept;

// Reads the payload above back; fails closed with MALFORMED_RECORD
// (record_number and byte_offset 0) on any deviation from it or from the
// rules of encode_clock_regression(), or RESOURCE_EXHAUSTED. Pure.
[[nodiscard]] JournalResult<ClockRegressionRecord>
decode_clock_regression(std::span<const std::uint8_t> payload) noexcept;

// What a writer stores for `entry` when the previous record's time is
// `previous` (none for an empty journal): `entry` alone if its time is not
// lower; otherwise a CLOCK_REGRESSION entry from the same producer, then
// `entry`, both at `previous`. Fails with INVALID_ENTRY (record_number and
// byte_offset 0) for an entry encode_next_record() would refuse or one of
// type CLOCK_REGRESSION (only writers create those); or RESOURCE_EXHAUSTED.
// Pure: nothing is written.
[[nodiscard]] JournalResult<std::vector<JournalEntry>>
time_ordered_entries(std::optional<domain::Timestamp> previous, const JournalEntry& entry) noexcept;

// Time order of verified records (from verify_journal()).
struct TimeOrderReport {
    std::uint64_t clock_regressions;  // CLOCK_REGRESSION records, each checked.
    std::uint64_t backward_steps;     // Records earlier than the record before them.
    std::uint64_t first_backward;     // Sequence number of the first such record; 0 if none.

    friend constexpr bool operator==(const TimeOrderReport&, const TimeOrderReport&) = default;
};

// Counts backward steps (only journals written before TPLAT-067 have any)
// and checks every CLOCK_REGRESSION record: a valid payload, its own time
// equal to `recorded_at`, and a next record from the same producer with type
// `entry_type` at the same time. Fails with MALFORMED_RECORD (the evidence
// record's sequence number, byte_offset 0) otherwise. Pure.
[[nodiscard]] JournalResult<TimeOrderReport>
check_time_order(const std::vector<JournalRecord>& records) noexcept;

// ---------------------------------------------------------------------------
// Ports
// ---------------------------------------------------------------------------

// Appends records. See the header comment for the halting rule.
class JournalWriter {
  public:
    virtual ~JournalWriter() = default;

    // Appends `entry` as the next record and returns it once it is durable.
    // If its time is lower than the previous record's, a CLOCK_REGRESSION
    // record is appended first and both carry the previous record's time
    // (time_ordered_entries()); the returned record is the entry's.
    [[nodiscard]] virtual JournalResult<JournalRecord>
    append(const JournalEntry& entry) noexcept = 0;
    // True once any append has failed.
    [[nodiscard]] virtual bool halted() const noexcept = 0;
    // The last record confirmed durable by append().
    [[nodiscard]] virtual JournalHead head() const noexcept = 0;

  protected:
    JournalWriter() = default;
    JournalWriter(const JournalWriter&) = default;
    JournalWriter(JournalWriter&&) = default;
    JournalWriter& operator=(const JournalWriter&) = default;
    JournalWriter& operator=(JournalWriter&&) = default;
};

// Reads the whole journal back and verifies it.
class JournalReader {
  public:
    virtual ~JournalReader() = default;

    [[nodiscard]] virtual JournalResult<std::vector<JournalRecord>> read_all() const noexcept = 0;

  protected:
    JournalReader() = default;
    JournalReader(const JournalReader&) = default;
    JournalReader(JournalReader&&) = default;
    JournalReader& operator=(const JournalReader&) = default;
    JournalReader& operator=(JournalReader&&) = default;
};

}  // namespace trading_platform::audit
