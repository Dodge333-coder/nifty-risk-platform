// Record encoding and verification for the audit journal (TPLAT-014). See
// include/trading_platform/audit/journal.hpp for the format and the rules.

#include <trading_platform/audit/journal.hpp>
#include <trading_platform/audit/sha256.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace trading_platform::audit {

namespace {

// Offsets inside the body.
constexpr std::size_t body_sequence = 0;
constexpr std::size_t body_timestamp = 8;
constexpr std::size_t body_producer = 16;
constexpr std::size_t body_type = 24;
constexpr std::size_t body_payload_length = 25;
constexpr std::size_t body_payload = 29;

static_assert(body_payload + record_hash_bytes == body_fixed_bytes);
static_assert(record_overhead_bytes == 101);
static_assert(body_fixed_bytes + max_payload_bytes <= std::numeric_limits<std::uint32_t>::max());

void put_u64(std::vector<std::uint8_t>& out, std::uint64_t v)
{
    for (unsigned shift = 0; shift < 64u; shift += 8u) {
        out.push_back(static_cast<std::uint8_t>(v >> shift));
    }
}

void put_u32(std::vector<std::uint8_t>& out, std::uint32_t v)
{
    for (unsigned shift = 0; shift < 32u; shift += 8u) {
        out.push_back(static_cast<std::uint8_t>(v >> shift));
    }
}

std::uint64_t get_u64(std::span<const std::uint8_t> in, std::size_t offset)
{
    std::uint64_t v = 0;
    for (std::size_t i = 0; i < 8u; ++i) {
        v |= std::uint64_t{in[offset + i]} << (8u * i);
    }
    return v;
}

std::uint32_t get_u32(std::span<const std::uint8_t> in, std::size_t offset)
{
    std::uint32_t v = 0;
    for (std::size_t i = 0; i < 4u; ++i) {
        v |= std::uint32_t{in[offset + i]} << (8u * i);
    }
    return v;
}

domain::Sha256Digest digest_at(std::span<const std::uint8_t> in, std::size_t offset)
{
    domain::Sha256Digest::Bytes bytes{};
    std::copy_n(in.begin() + static_cast<std::ptrdiff_t>(offset), bytes.size(), bytes.begin());
    return domain::Sha256Digest{bytes};
}

// Sequence number of the record after `head`, or 0 if there is none.
std::uint64_t next_record_number(const JournalHead& head) noexcept
{
    const auto next = domain::SequenceNumber{head.record_count}.next();
    return next ? next->value() : 0u;
}

// ---------------------------------------------------------------------------
// Payload encoding and decoding helpers
// ---------------------------------------------------------------------------

// Two's-complement bit pattern (conversion is modular in C++20).
void put_i64(std::vector<std::uint8_t>& out, std::int64_t v)
{
    put_u64(out, static_cast<std::uint64_t>(v));
}

void put_flag(std::vector<std::uint8_t>& out, bool present)
{
    out.push_back(static_cast<std::uint8_t>(present ? 1 : 0));
}

void put_digest(std::vector<std::uint8_t>& out, const domain::Sha256Digest& d)
{
    out.insert(out.end(), d.bytes().begin(), d.bytes().end());
}

// Contract ID, producer ID, sequence number, produced-at.
void put_header(std::vector<std::uint8_t>& out, const domain::ContractHeader& h)
{
    put_u64(out, h.id().value());
    put_u64(out, h.producer().value());
    put_u64(out, h.sequence().value());
    put_i64(out, h.produced_at().nanoseconds_since_epoch());
}

const JournalFailure malformed_payload{JournalError::MALFORMED_RECORD, 0, 0};
const JournalFailure invalid_entry{JournalError::INVALID_ENTRY, 0, 0};
const JournalFailure resource_exhausted{JournalError::RESOURCE_EXHAUSTED, 0, 0};

// Reads a payload front to back. Any read past the end, or a flag other than
// 0 or 1, clears ok(); later reads then return zero. Callers check ok() (or
// at_end()) once, after the last read.
class PayloadReader {
  public:
    explicit PayloadReader(std::span<const std::uint8_t> in) noexcept : in_{in} {}

    bool ok() const noexcept { return ok_; }
    // Everything read and nothing left over.
    bool at_end() const noexcept { return ok_ && pos_ == in_.size(); }
    void fail() noexcept { ok_ = false; }
    std::size_t remaining() const noexcept { return ok_ ? in_.size() - pos_ : 0u; }

    std::uint8_t u8() noexcept { return static_cast<std::uint8_t>(take(1)); }
    std::uint32_t u32() noexcept { return static_cast<std::uint32_t>(take(4)); }
    std::uint64_t u64() noexcept { return take(8); }
    // Two's-complement bit pattern (conversion is modular in C++20).
    std::int64_t i64() noexcept { return static_cast<std::int64_t>(take(8)); }

    bool flag() noexcept
    {
        const std::uint8_t v = u8();
        if (v > 1u) {
            ok_ = false;
        }
        return v == 1u;
    }

    domain::Sha256Digest digest() noexcept
    {
        domain::Sha256Digest::Bytes bytes{};
        if (remaining() < bytes.size()) {
            ok_ = false;
            return domain::Sha256Digest{bytes};
        }
        std::copy_n(in_.begin() + static_cast<std::ptrdiff_t>(pos_), bytes.size(), bytes.begin());
        pos_ += bytes.size();
        return domain::Sha256Digest{bytes};
    }

    // A u8 length, then that many bytes.
    std::string text()
    {
        const std::size_t length = u8();
        if (remaining() < length) {
            ok_ = false;
            return {};
        }
        std::string out(in_.begin() + static_cast<std::ptrdiff_t>(pos_),
                        in_.begin() + static_cast<std::ptrdiff_t>(pos_ + length));
        pos_ += length;
        return out;
    }

    // A value read after an absent flag must be zero.
    void expect_zero(std::uint64_t v) noexcept
    {
        if (v != 0u) {
            ok_ = false;
        }
    }

  private:
    std::uint64_t take(std::size_t width) noexcept
    {
        if (remaining() < width) {
            ok_ = false;
            return 0;
        }
        std::uint64_t v = 0;
        for (std::size_t i = 0; i < width; ++i) {
            v |= std::uint64_t{in_[pos_ + i]} << (8u * i);
        }
        pos_ += width;
        return v;
    }

    std::span<const std::uint8_t> in_;
    std::size_t pos_ = 0;
    bool ok_ = true;
};

// The enumerator of `all` with numeric value v, if any.
template <typename Enum, std::size_t N>
std::optional<Enum> enum_from(std::uint8_t v, const std::array<Enum, N>& all) noexcept
{
    for (const Enum e : all) {
        if (static_cast<std::uint8_t>(e) == v) {
            return e;
        }
    }
    return std::nullopt;
}

constexpr std::array<domain::TimeHealth, 5> all_time_health{
    domain::TimeHealth::NO_OBSERVATION,    domain::TimeHealth::RELIABLE,
    domain::TimeHealth::BACKWARD_JUMP,     domain::TimeHealth::FORWARD_JUMP,
    domain::TimeHealth::INTERVAL_OVERFLOW,
};

constexpr std::array<domain::PositionSource, 2> all_position_sources{
    domain::PositionSource::INTERNAL,
    domain::PositionSource::EXTERNAL,
};

constexpr std::array<ConfigLifecycleStage, 3> all_lifecycle_stages{
    ConfigLifecycleStage::LOAD,
    ConfigLifecycleStage::VALIDATION,
    ConfigLifecycleStage::ACTIVATION,
};

constexpr std::array<ConfigLifecycleOutcome, 2> all_lifecycle_outcomes{
    ConfigLifecycleOutcome::ACCEPTED,
    ConfigLifecycleOutcome::REJECTED,
};

constexpr std::array<domain::OrderEventType, 8> all_order_event_types{
    domain::OrderEventType::ACK,
    domain::OrderEventType::REJECT,
    domain::OrderEventType::PARTIAL_FILL,
    domain::OrderEventType::FULL_FILL,
    domain::OrderEventType::CANCEL_CONFIRMED,
    domain::OrderEventType::CANCEL_REJECTED,
    domain::OrderEventType::EXPIRY,
    domain::OrderEventType::SEND_UNKNOWN,
};

constexpr std::array<domain::TransitionOutcome, 3> all_transition_outcomes{
    domain::TransitionOutcome::APPLIED,
    domain::TransitionOutcome::LATE_FILL_ANOMALY,
    domain::TransitionOutcome::INVALID,
};

constexpr std::array<domain::InvalidTransitionReason, 8> all_invalid_reasons{
    domain::InvalidTransitionReason::NOT_IN_TABLE,
    domain::InvalidTransitionReason::MALFORMED_INPUT,
    domain::InvalidTransitionReason::OVERFILL,
    domain::InvalidTransitionReason::FILL_TYPE_MISMATCH,
    domain::InvalidTransitionReason::FILLED_QUANTITY_DECREASED,
    domain::InvalidTransitionReason::REPORTED_QUANTITY_MISMATCH,
    domain::InvalidTransitionReason::INVALID_RESOLUTION_TARGET,
    domain::InvalidTransitionReason::CONTRADICTS_CANCEL_REJECT,
};

template <typename Enum, std::size_t N>
bool is_one_of(Enum v, const std::array<Enum, N>& all) noexcept
{
    return std::find(all.begin(), all.end(), v) != all.end();
}

std::optional<domain::ContractHeader> read_header(PayloadReader& in) noexcept
{
    const domain::ContractId id{in.u64()};
    const domain::ProducerId producer{in.u64()};
    const domain::SequenceNumber sequence{in.u64()};
    const domain::Timestamp produced_at{in.i64()};
    if (!in.ok()) {
        return std::nullopt;
    }
    auto header = domain::ContractHeader::create(id, producer, sequence, produced_at);
    if (!header.has_value()) {
        return std::nullopt;
    }
    return header.value();
}

// A u8 length, then the text of a bounded string (at most 255 bytes).
void put_text(std::vector<std::uint8_t>& out, std::string_view text)
{
    out.push_back(static_cast<std::uint8_t>(text.size()));
    out.insert(out.end(), text.begin(), text.end());
}

// A presence flag, then put_text() of the value (length 0 when absent).
template <typename Bounded>
void put_optional_text(std::vector<std::uint8_t>& out, const std::optional<Bounded>& value)
{
    put_flag(out, value.has_value());
    put_text(out, value ? value->view() : std::string_view{});
}

// Reads what put_optional_text() wrote. Sets `valid` to false for a length
// behind an absent flag or text that is not a valid bounded string.
template <typename Bounded>
std::optional<Bounded> read_optional_text(PayloadReader& in, bool& valid)
{
    const bool present = in.flag();
    const std::string text = in.text();
    if (!present) {
        valid = valid && text.empty();
        return std::nullopt;
    }
    auto value = Bounded::create(text);
    valid = valid && value.has_value();
    return value;
}

}  // namespace

JournalResult<EncodedRecord> encode_next_record(const JournalHead& head,
                                                const JournalEntry& entry) noexcept
{
    const std::uint64_t number = next_record_number(head);
    try {
        if (!entry.producer.is_valid() || !is_defined(entry.type) ||
            entry.payload.size() > max_payload_bytes) {
            return JournalFailure{JournalError::INVALID_ENTRY, number, 0};
        }
        const auto sequence = domain::SequenceNumber{head.record_count}.next();
        if (!sequence) {
            return JournalFailure{JournalError::SEQUENCE_EXHAUSTED, 0, 0};
        }

        std::vector<std::uint8_t> body;
        body.reserve(body_fixed_bytes + entry.payload.size());
        put_u64(body, sequence->value());
        // Two's-complement bit pattern (conversion is modular in C++20).
        put_u64(body, static_cast<std::uint64_t>(entry.timestamp.nanoseconds_since_epoch()));
        put_u64(body, entry.producer.value());
        body.push_back(static_cast<std::uint8_t>(entry.type));
        put_u32(body, static_cast<std::uint32_t>(entry.payload.size()));
        body.insert(body.end(), entry.payload.begin(), entry.payload.end());
        const auto& previous = head.last_hash.bytes();
        body.insert(body.end(), previous.begin(), previous.end());

        const auto hash = sha256(std::span<const std::uint8_t>{body});
        if (!hash) {
            return JournalFailure{JournalError::INVALID_ENTRY, number, 0};
        }

        std::vector<std::uint8_t> bytes;
        bytes.reserve(record_prefix_bytes + body.size() + record_hash_bytes);
        bytes.insert(bytes.end(), record_magic.begin(), record_magic.end());
        put_u32(bytes, static_cast<std::uint32_t>(body.size()));
        bytes.insert(bytes.end(), body.begin(), body.end());
        bytes.insert(bytes.end(), hash->bytes().begin(), hash->bytes().end());

        JournalRecord record{*sequence,     entry.timestamp, entry.producer, entry.type,
                             entry.payload, head.last_hash,  *hash};
        return EncodedRecord{std::move(record), std::move(bytes),
                             JournalHead{sequence->value(), *hash}};
    } catch (...) {
        return JournalFailure{JournalError::RESOURCE_EXHAUSTED, number, 0};
    }
}

JournalResult<std::vector<JournalRecord>>
verify_journal(std::span<const std::uint8_t> bytes, std::optional<JournalHead> expected) noexcept
{
    JournalHead head = JournalHead::genesis();
    std::size_t offset = 0;
    try {
        std::vector<JournalRecord> records;
        while (offset < bytes.size()) {
            // Cannot overflow: every record takes at least 101 bytes.
            const std::uint64_t number = head.record_count + 1u;
            const auto fail = [&](JournalError error) {
                return JournalFailure{error, number, static_cast<std::uint64_t>(offset)};
            };

            const std::size_t remaining = bytes.size() - offset;
            if (remaining < record_prefix_bytes) {
                return fail(JournalError::TRUNCATED_RECORD);
            }
            if (!std::equal(record_magic.begin(), record_magic.end(),
                            bytes.begin() + static_cast<std::ptrdiff_t>(offset))) {
                return fail(JournalError::MALFORMED_RECORD);
            }
            const std::size_t body_length = get_u32(bytes, offset + 4u);
            if (body_length < body_fixed_bytes ||
                body_length - body_fixed_bytes > max_payload_bytes) {
                return fail(JournalError::MALFORMED_RECORD);
            }
            // Cannot overflow: body_length <= 61 + 1 MiB.
            if (remaining - record_prefix_bytes < body_length + record_hash_bytes) {
                return fail(JournalError::TRUNCATED_RECORD);
            }

            const auto body = bytes.subspan(offset + record_prefix_bytes, body_length);
            const auto stored_hash = digest_at(bytes, offset + record_prefix_bytes + body_length);
            const auto computed_hash = sha256(body);
            if (!computed_hash || *computed_hash != stored_hash) {
                return fail(JournalError::CORRUPTED_CHAIN);
            }

            const std::size_t payload_length = get_u32(body, body_payload_length);
            const auto type = static_cast<domain::AuditEventType>(body[body_type]);
            const domain::ProducerId producer{get_u64(body, body_producer)};
            if (payload_length != body_length - body_fixed_bytes || !is_defined(type) ||
                !producer.is_valid()) {
                return fail(JournalError::MALFORMED_RECORD);
            }
            const domain::SequenceNumber sequence{get_u64(body, body_sequence)};
            if (sequence.value() != number) {
                return fail(JournalError::SEQUENCE_GAP);
            }
            const auto previous_hash = digest_at(body, body_payload + payload_length);
            if (previous_hash != head.last_hash) {
                return fail(JournalError::CORRUPTED_CHAIN);
            }

            const auto payload = body.subspan(body_payload, payload_length);
            records.push_back(JournalRecord{
                sequence,
                domain::Timestamp{static_cast<std::int64_t>(get_u64(body, body_timestamp))},
                producer,
                type,
                std::vector<std::uint8_t>(payload.begin(), payload.end()),
                previous_hash,
                stored_hash,
            });
            head = JournalHead{number, stored_hash};
            offset += record_prefix_bytes + body_length + record_hash_bytes;
        }

        if (expected && expected->record_count != 0) {
            const bool present =
                expected->record_count <= records.size() &&
                records[static_cast<std::size_t>(expected->record_count - 1u)].record_hash ==
                    expected->last_hash;
            if (!present) {
                return JournalFailure{JournalError::HEAD_MISMATCH, expected->record_count,
                                      static_cast<std::uint64_t>(offset)};
            }
        }
        return records;
    } catch (...) {
        return JournalFailure{JournalError::RESOURCE_EXHAUSTED, head.record_count + 1u,
                              static_cast<std::uint64_t>(offset)};
    }
}

JournalHead head_of(const std::vector<JournalRecord>& records) noexcept
{
    if (records.empty()) {
        return JournalHead::genesis();
    }
    return JournalHead{records.back().sequence.value(), records.back().record_hash};
}

JournalResult<std::vector<std::uint8_t>>
encode_risk_decision(const domain::RiskDecision& decision,
                     std::optional<domain::OrderId> client_order_id) noexcept
{
    const auto put_u8 = [](std::vector<std::uint8_t>& out, auto v) {
        out.push_back(static_cast<std::uint8_t>(v));
    };
    try {
        const auto& codes = decision.secondary_codes();
        if (codes.size() > std::numeric_limits<std::uint8_t>::max()) {
            return JournalFailure{JournalError::INVALID_ENTRY, 0, 0};
        }
        if (client_order_id.has_value() != decision.is_approved() ||
            (client_order_id && !client_order_id->is_valid())) {
            return JournalFailure{JournalError::INVALID_ENTRY, 0, 0};
        }
        std::vector<std::uint8_t> out;
        out.push_back(risk_decision_format_version);

        const auto& header = decision.header();
        put_u64(out, header.id().value());
        put_u64(out, header.producer().value());
        put_u64(out, header.sequence().value());
        put_i64(out, header.produced_at().nanoseconds_since_epoch());

        put_u64(out, decision.decision_id().value());
        put_u64(out, decision.intent_id().value());
        put_u8(out, decision.type());

        const auto primary = decision.primary_code();
        put_u8(out, primary.has_value() ? 1 : 0);
        put_u8(out, primary.has_value() ? static_cast<std::uint8_t>(*primary) : 0);
        put_u8(out, codes.size());
        for (const domain::RejectionCode code : codes) {
            put_u8(out, code);
        }

        const auto& config = decision.config();
        put_u8(out, config.has_value() ? 1 : 0);
        if (config) {
            const std::string_view version = config->version.view();
            if (version.size() > std::numeric_limits<std::uint8_t>::max()) {
                return JournalFailure{JournalError::INVALID_ENTRY, 0, 0};
            }
            put_u8(out, version.size());
            out.insert(out.end(), version.begin(), version.end());
            const auto& checksum = config->checksum.bytes();
            out.insert(out.end(), checksum.begin(), checksum.end());
        }

        put_i64(out, decision.decided_at().nanoseconds_since_epoch());
        put_i64(out, decision.expires_at().nanoseconds_since_epoch());

        const auto& terms = decision.terms();
        put_u64(out, terms.instrument().value());
        put_u64(out, terms.strategy().value());
        put_u8(out, terms.side());
        put_i64(out, terms.quantity().value());
        put_u8(out, terms.type());
        const auto limit = terms.limit_price();
        put_u8(out, limit.has_value() ? 1 : 0);
        put_i64(out, limit.has_value() ? limit->units() : 0);
        put_u8(out, terms.time_in_force());
        put_flag(out, client_order_id.has_value());
        put_u64(out, client_order_id ? client_order_id->value() : 0u);
        return out;
    } catch (...) {
        return JournalFailure{JournalError::RESOURCE_EXHAUSTED, 0, 0};
    }
}

JournalResult<JournalEntry>
risk_decision_entry(const domain::RiskDecision& decision,
                    std::optional<domain::OrderId> client_order_id) noexcept
{
    auto payload = encode_risk_decision(decision, client_order_id);
    if (!payload.has_value()) {
        return payload.failure();
    }
    try {
        return JournalEntry{decision.decided_at(), decision.header().producer(),
                            domain::AuditEventType::RISK_DECISION, std::move(payload).value()};
    } catch (...) {
        return JournalFailure{JournalError::RESOURCE_EXHAUSTED, 0, 0};
    }
}

JournalResult<std::vector<std::uint8_t>>
encode_config_lifecycle(const ConfigLifecycleRecord& record) noexcept
{
    // Length byte, then the bytes. False if longer than 255 bytes.
    const auto put_text = [](std::vector<std::uint8_t>& out, std::string_view text) {
        if (text.size() > std::numeric_limits<std::uint8_t>::max()) {
            return false;
        }
        out.push_back(static_cast<std::uint8_t>(text.size()));
        out.insert(out.end(), text.begin(), text.end());
        return true;
    };
    const JournalFailure invalid{JournalError::INVALID_ENTRY, 0, 0};
    try {
        const bool stage_ok = record.stage == ConfigLifecycleStage::LOAD ||
                              record.stage == ConfigLifecycleStage::VALIDATION ||
                              record.stage == ConfigLifecycleStage::ACTIVATION;
        const bool outcome_ok = record.outcome == ConfigLifecycleOutcome::ACCEPTED ||
                                record.outcome == ConfigLifecycleOutcome::REJECTED;
        if (!stage_ok || !outcome_ok ||
            record.reason.has_value() != (record.outcome == ConfigLifecycleOutcome::REJECTED)) {
            return invalid;
        }

        std::vector<std::uint8_t> out;
        out.push_back(config_lifecycle_format_version);
        out.push_back(static_cast<std::uint8_t>(record.stage));
        out.push_back(static_cast<std::uint8_t>(record.outcome));
        const auto flag = [](bool present) { return static_cast<std::uint8_t>(present ? 1 : 0); };
        out.push_back(flag(record.reason.has_value()));
        out.push_back(record.reason.value_or(std::uint8_t{0}));
        out.push_back(flag(record.key.has_value()));
        out.push_back(record.key.value_or(std::uint8_t{0}));
        put_u32(out, record.line);
        put_digest(out, record.text_sha256);

        out.push_back(flag(record.config.has_value()));
        if (record.config) {
            if (!put_text(out, record.config->version.view())) {
                return invalid;
            }
            put_digest(out, record.config->checksum);
        }
        out.push_back(flag(record.effective_from.has_value()));
        put_i64(out, record.effective_from ? record.effective_from->nanoseconds_since_epoch() : 0);

        if (!put_text(out, record.approved_version.view())) {
            return invalid;
        }
        put_digest(out, record.approved_checksum);
        if (!put_text(out, record.change_record_id) || !put_text(out, record.author) ||
            !put_text(out, record.approver)) {
            return invalid;
        }
        put_i64(out, record.approved_at.nanoseconds_since_epoch());
        return out;
    } catch (...) {
        return JournalFailure{JournalError::RESOURCE_EXHAUSTED, 0, 0};
    }
}

JournalResult<JournalEntry> config_lifecycle_entry(const ConfigLifecycleRecord& record,
                                                   domain::Timestamp at,
                                                   domain::ProducerId producer) noexcept
{
    auto payload = encode_config_lifecycle(record);
    if (!payload.has_value()) {
        return payload.failure();
    }
    try {
        return JournalEntry{at, producer, domain::AuditEventType::CONFIG_LIFECYCLE,
                            std::move(payload).value()};
    } catch (...) {
        return JournalFailure{JournalError::RESOURCE_EXHAUSTED, 0, 0};
    }
}

// ---------------------------------------------------------------------------
// Decoders (TPLAT-022)
// ---------------------------------------------------------------------------

JournalResult<RiskDecisionRecord>
decode_risk_decision(std::span<const std::uint8_t> payload) noexcept
{
    try {
        PayloadReader in{payload};
        const std::uint8_t version = in.u8();
        if (version != 1u && version != 2u) {
            return malformed_payload;
        }
        const domain::ContractId contract_id{in.u64()};
        const domain::ProducerId producer{in.u64()};
        const domain::SequenceNumber sequence{in.u64()};
        const domain::Timestamp produced_at{in.i64()};
        const domain::RiskDecisionId decision_id{in.u64()};
        const domain::IntentId intent_id{in.u64()};
        const auto type = enum_from(in.u8(), domain::all_risk_decision_types);

        const bool has_primary = in.flag();
        const std::uint8_t primary_value = in.u8();
        std::optional<domain::RejectionCode> primary;
        if (has_primary) {
            primary = enum_from(primary_value, domain::all_rejection_codes);
            if (!primary) {
                return malformed_payload;
            }
        } else {
            in.expect_zero(primary_value);
        }
        const std::size_t count = in.u8();
        std::vector<domain::RejectionCode> secondary;
        for (std::size_t i = 0; i < count && in.ok(); ++i) {
            const auto code = enum_from(in.u8(), domain::all_rejection_codes);
            if (!code) {
                return malformed_payload;
            }
            secondary.push_back(*code);
        }

        std::optional<domain::ConfigRecord> config;
        if (in.flag()) {
            const auto version_text = domain::ConfigVersion::create(in.text());
            const domain::Sha256Digest checksum = in.digest();
            if (!version_text) {
                return malformed_payload;
            }
            config = domain::ConfigRecord{*version_text, checksum};
        }

        const domain::Timestamp decided_at{in.i64()};
        const domain::Timestamp expires_at{in.i64()};
        const domain::InstrumentId instrument{in.u64()};
        const domain::StrategyId strategy{in.u64()};
        const auto side = enum_from(in.u8(), domain::all_sides);
        const domain::Quantity quantity{in.i64()};
        const auto order_type = enum_from(in.u8(), domain::all_order_types);
        const bool has_limit = in.flag();
        const std::int64_t limit_units = in.i64();
        if (!has_limit) {
            in.expect_zero(static_cast<std::uint64_t>(limit_units));
        }
        const auto time_in_force = enum_from(in.u8(), domain::all_times_in_force);

        std::optional<domain::OrderId> client_order_id;
        if (version == 2u) {
            const bool has_client = in.flag();
            const std::uint64_t client = in.u64();
            if (has_client) {
                client_order_id = domain::OrderId{client};
            } else {
                in.expect_zero(client);
            }
            const bool approved = type == domain::RiskDecisionType::APPROVED;
            if (has_client != approved || (has_client && !client_order_id->is_valid())) {
                return malformed_payload;
            }
        }
        if (!in.at_end() || !type || !side || !order_type || !time_in_force) {
            return malformed_payload;
        }
        return RiskDecisionRecord{
            version,
            contract_id,
            producer,
            sequence,
            produced_at,
            decision_id,
            intent_id,
            *type,
            primary,
            std::move(secondary),
            config,
            decided_at,
            expires_at,
            instrument,
            strategy,
            *side,
            quantity,
            *order_type,
            has_limit ? std::optional<domain::Price>{domain::Price::from_units(limit_units)}
                      : std::nullopt,
            *time_in_force,
            client_order_id,
        };
    } catch (...) {
        return resource_exhausted;
    }
}

JournalResult<ConfigLifecycleRecord>
decode_config_lifecycle(std::span<const std::uint8_t> payload) noexcept
{
    try {
        PayloadReader in{payload};
        if (in.u8() != config_lifecycle_format_version) {
            return malformed_payload;
        }
        const auto stage = enum_from(in.u8(), all_lifecycle_stages);
        const auto outcome = enum_from(in.u8(), all_lifecycle_outcomes);
        const bool has_reason = in.flag();
        const std::uint8_t reason = in.u8();
        const bool has_key = in.flag();
        const std::uint8_t key = in.u8();
        if (!has_reason) {
            in.expect_zero(reason);
        }
        if (!has_key) {
            in.expect_zero(key);
        }
        const std::uint32_t line = in.u32();
        const domain::Sha256Digest text_sha256 = in.digest();

        std::optional<domain::ConfigRecord> config;
        if (in.flag()) {
            const auto version = domain::ConfigVersion::create(in.text());
            const domain::Sha256Digest checksum = in.digest();
            if (!version) {
                return malformed_payload;
            }
            config = domain::ConfigRecord{*version, checksum};
        }
        const bool has_effective = in.flag();
        const std::int64_t effective = in.i64();
        if (!has_effective) {
            in.expect_zero(static_cast<std::uint64_t>(effective));
        }

        const auto approved_version = domain::ConfigVersion::create(in.text());
        const domain::Sha256Digest approved_checksum = in.digest();
        std::string change_record_id = in.text();
        std::string author = in.text();
        std::string approver = in.text();
        const domain::Timestamp approved_at{in.i64()};

        if (!in.at_end() || !stage || !outcome || !approved_version ||
            has_reason != (*outcome == ConfigLifecycleOutcome::REJECTED)) {
            return malformed_payload;
        }
        return ConfigLifecycleRecord{
            *stage,
            *outcome,
            has_reason ? std::optional<std::uint8_t>{reason} : std::nullopt,
            has_key ? std::optional<std::uint8_t>{key} : std::nullopt,
            line,
            text_sha256,
            config,
            has_effective ? std::optional<domain::Timestamp>{domain::Timestamp{effective}}
                          : std::nullopt,
            *approved_version,
            approved_checksum,
            std::move(change_record_id),
            std::move(author),
            std::move(approver),
            approved_at,
        };
    } catch (...) {
        return resource_exhausted;
    }
}

// ---------------------------------------------------------------------------
// Risk evaluation input (TPLAT-022)
// ---------------------------------------------------------------------------

JournalResult<std::vector<std::uint8_t>>
encode_risk_evaluation_input(const RiskEvaluationInputRecord& record) noexcept
{
    try {
        const auto& ids = record.live_client_order_ids;
        if (!is_one_of(record.trading_state, domain::all_reachable_trading_states) ||
            !is_one_of(record.time_health, all_time_health) ||
            !is_one_of(record.position.source(), all_position_sources) ||
            !record.kill_switch_epoch || ids.size() > max_payload_bytes / 8u) {
            return invalid_entry;
        }
        std::vector<std::uint8_t> out;
        out.push_back(risk_evaluation_input_format_version);
        out.push_back(static_cast<std::uint8_t>(record.trading_state));

        const domain::OrderIntent& intent = record.intent;
        const domain::OrderTerms& terms = intent.terms();
        put_header(out, intent.header());
        put_u64(out, intent.intent_id().value());
        put_u64(out, terms.instrument().value());
        put_u64(out, terms.strategy().value());
        out.push_back(static_cast<std::uint8_t>(terms.side()));
        put_i64(out, terms.quantity().value());
        out.push_back(static_cast<std::uint8_t>(terms.type()));
        put_flag(out, terms.limit_price().has_value());
        put_i64(out, terms.limit_price() ? terms.limit_price()->units() : 0);
        out.push_back(static_cast<std::uint8_t>(terms.time_in_force()));

        const domain::MarketState& market = record.market;
        put_header(out, market.header());
        put_u64(out, market.instrument().value());
        put_flag(out, market.last_valid_price().has_value());
        put_i64(out, market.last_valid_price() ? market.last_valid_price()->units() : 0);
        put_i64(out, market.as_of().nanoseconds_since_epoch());
        put_i64(out, market.age().nanoseconds());
        put_flag(out, market.validity().price_valid);
        put_flag(out, market.validity().in_sequence);
        put_flag(out, market.validity().not_crossed);

        const domain::PositionSnapshot& position = record.position;
        put_header(out, position.header());
        put_u64(out, position.instrument().value());
        out.push_back(static_cast<std::uint8_t>(position.source()));
        put_i64(out, position.net_position().value());
        put_u32(out, position.open_order_count());
        put_i64(out, position.realized_pnl().units());
        put_i64(out, position.unrealized_pnl().units());
        put_i64(out, position.as_of().nanoseconds_since_epoch());

        put_i64(out, record.working_buy_quantity.value());
        put_i64(out, record.working_sell_quantity.value());
        put_u32(out, record.open_order_count);
        put_u32(out, record.unresolved_order_count);
        put_u32(out, static_cast<std::uint32_t>(ids.size()));
        for (const domain::OrderId id : ids) {
            put_u64(out, id.value());
        }
        put_i64(out, record.gross_exposure.units());
        put_i64(out, record.net_exposure.units());
        put_i64(out, record.daily_loss.units());
        put_i64(out, record.drawdown.units());
        put_flag(out, record.margin.has_value());
        put_i64(out, record.margin ? record.margin->available.units() : 0);
        put_i64(out, record.margin ? record.margin->required.units() : 0);
        put_flag(out, record.kill_switch_active);
        out.push_back(record.execution_health);
        out.push_back(static_cast<std::uint8_t>(record.time_health));
        put_u64(out, record.kill_switch_epoch->value());
        if (out.size() > max_payload_bytes) {
            return invalid_entry;
        }
        return out;
    } catch (...) {
        return resource_exhausted;
    }
}

JournalResult<RiskEvaluationInputRecord>
decode_risk_evaluation_input(std::span<const std::uint8_t> payload) noexcept
{
    try {
        PayloadReader in{payload};
        const std::uint8_t version = in.u8();
        if (version != 1u && version != risk_evaluation_input_format_version) {
            return malformed_payload;
        }
        const auto trading_state = enum_from(in.u8(), domain::all_reachable_trading_states);

        // Intent.
        const auto intent_header = read_header(in);
        const domain::IntentId intent_id{in.u64()};
        const domain::InstrumentId instrument{in.u64()};
        const domain::StrategyId strategy{in.u64()};
        const auto side = enum_from(in.u8(), domain::all_sides);
        const domain::Quantity quantity{in.i64()};
        const auto order_type = enum_from(in.u8(), domain::all_order_types);
        const bool has_limit = in.flag();
        const std::int64_t limit_units = in.i64();
        if (!has_limit) {
            in.expect_zero(static_cast<std::uint64_t>(limit_units));
        }
        const auto time_in_force = enum_from(in.u8(), domain::all_times_in_force);
        if (!in.ok() || !intent_header || !side || !order_type || !time_in_force) {
            return malformed_payload;
        }
        const auto terms = domain::OrderTerms::create(
            instrument, strategy, *side, quantity, *order_type,
            has_limit ? std::optional<domain::Price>{domain::Price::from_units(limit_units)}
                      : std::nullopt,
            *time_in_force);
        if (!terms.has_value()) {
            return malformed_payload;
        }
        auto intent = domain::OrderIntent::create(*intent_header, intent_id, terms.value());
        if (!intent.has_value()) {
            return malformed_payload;
        }

        // Market state.
        const auto market_header = read_header(in);
        const domain::InstrumentId market_instrument{in.u64()};
        const bool has_price = in.flag();
        const std::int64_t price_units = in.i64();
        if (!has_price) {
            in.expect_zero(static_cast<std::uint64_t>(price_units));
        }
        const domain::Timestamp market_as_of{in.i64()};
        const domain::Duration age{in.i64()};
        const bool price_valid = in.flag();
        const bool in_sequence = in.flag();
        const bool not_crossed = in.flag();
        if (!in.ok() || !market_header) {
            return malformed_payload;
        }
        auto market = domain::MarketState::create(
            *market_header, market_instrument,
            has_price ? std::optional<domain::Price>{domain::Price::from_units(price_units)}
                      : std::nullopt,
            market_as_of, age, domain::MarketValidity{price_valid, in_sequence, not_crossed});
        if (!market.has_value()) {
            return malformed_payload;
        }

        // Position snapshot.
        const auto position_header = read_header(in);
        const domain::InstrumentId position_instrument{in.u64()};
        const auto source = enum_from(in.u8(), all_position_sources);
        const domain::Quantity net_position{in.i64()};
        const std::uint32_t snapshot_open_orders = in.u32();
        const domain::Money realized = domain::Money::from_units(in.i64());
        const domain::Money unrealized = domain::Money::from_units(in.i64());
        const domain::Timestamp position_as_of{in.i64()};
        if (!in.ok() || !position_header || !source) {
            return malformed_payload;
        }
        auto position = domain::PositionSnapshot::create(
            *position_header, position_instrument, *source, net_position, snapshot_open_orders,
            realized, unrealized, position_as_of);
        if (!position.has_value()) {
            return malformed_payload;
        }

        // Working orders, aggregates, and health.
        const domain::Quantity working_buy{in.i64()};
        const domain::Quantity working_sell{in.i64()};
        const std::uint32_t open_order_count = in.u32();
        const std::uint32_t unresolved_order_count = in.u32();
        const std::size_t id_count = in.u32();
        if (id_count > in.remaining() / 8u) {
            return malformed_payload;
        }
        std::vector<domain::OrderId> ids;
        ids.reserve(id_count);
        for (std::size_t i = 0; i < id_count; ++i) {
            ids.push_back(domain::OrderId{in.u64()});
        }
        const domain::Money gross = domain::Money::from_units(in.i64());
        const domain::Money net = domain::Money::from_units(in.i64());
        const domain::Money daily_loss = domain::Money::from_units(in.i64());
        const domain::Money drawdown = domain::Money::from_units(in.i64());
        const bool has_margin = in.flag();
        const std::int64_t available = in.i64();
        const std::int64_t required = in.i64();
        if (!has_margin) {
            in.expect_zero(static_cast<std::uint64_t>(available));
            in.expect_zero(static_cast<std::uint64_t>(required));
        }
        const bool kill_switch_active = in.flag();
        const std::uint8_t execution_health = in.u8();
        const auto time_health = enum_from(in.u8(), all_time_health);
        std::optional<domain::KillSwitchEpoch> kill_switch_epoch;
        if (version == risk_evaluation_input_format_version) {
            kill_switch_epoch = domain::KillSwitchEpoch{in.u64()};
        }
        if (!in.at_end() || !trading_state || !time_health) {
            return malformed_payload;
        }
        return RiskEvaluationInputRecord{
            *trading_state,
            intent.value(),
            market.value(),
            position.value(),
            working_buy,
            working_sell,
            open_order_count,
            unresolved_order_count,
            std::move(ids),
            gross,
            net,
            daily_loss,
            drawdown,
            has_margin
                ? std::optional<MarginRecord>{MarginRecord{domain::Money::from_units(available),
                                                           domain::Money::from_units(required)}}
                : std::nullopt,
            kill_switch_active,
            kill_switch_epoch,
            execution_health,
            *time_health,
        };
    } catch (...) {
        return resource_exhausted;
    }
}

JournalResult<JournalEntry> risk_evaluation_input_entry(const RiskEvaluationInputRecord& record,
                                                        domain::Timestamp at,
                                                        domain::ProducerId producer) noexcept
{
    auto payload = encode_risk_evaluation_input(record);
    if (!payload.has_value()) {
        return payload.failure();
    }
    try {
        return JournalEntry{at, producer, domain::AuditEventType::RISK_EVALUATION_INPUT,
                            std::move(payload).value()};
    } catch (...) {
        return resource_exhausted;
    }
}

// ---------------------------------------------------------------------------
// Order event, order transition, and duplicate payloads (TPLAT-053)
// ---------------------------------------------------------------------------

JournalResult<std::vector<std::uint8_t>>
encode_order_event_record(const domain::OrderEvent& event) noexcept
{
    try {
        if (!is_one_of(event.type(), all_order_event_types)) {
            return invalid_entry;
        }
        std::vector<std::uint8_t> out;
        out.push_back(order_event_record_format_version);
        put_header(out, event.header());
        put_u64(out, event.client_order_id().value());
        put_optional_text(out, event.external_order_id());
        out.push_back(static_cast<std::uint8_t>(event.type()));
        put_i64(out, event.fill_quantity().value());
        put_flag(out, event.fill_price().has_value());
        put_i64(out, event.fill_price() ? event.fill_price()->units() : 0);
        put_i64(out, event.event_time().nanoseconds_since_epoch());
        put_optional_text(out, event.venue_fill_id());
        return out;
    } catch (...) {
        return resource_exhausted;
    }
}

JournalResult<domain::OrderEvent>
decode_order_event_record(std::span<const std::uint8_t> payload) noexcept
{
    try {
        PayloadReader in{payload};
        if (in.u8() != order_event_record_format_version) {
            return malformed_payload;
        }
        const auto header = read_header(in);
        const domain::OrderId client_order_id{in.u64()};
        bool valid = true;
        const auto external = read_optional_text<domain::ExternalOrderId>(in, valid);
        const auto type = enum_from(in.u8(), all_order_event_types);
        const domain::Quantity fill_quantity{in.i64()};
        const bool has_price = in.flag();
        const std::int64_t price_units = in.i64();
        if (!has_price) {
            in.expect_zero(static_cast<std::uint64_t>(price_units));
        }
        const domain::Timestamp event_time{in.i64()};
        const auto fill_id = read_optional_text<domain::VenueFillId>(in, valid);
        if (!in.at_end() || !valid || !header || !type) {
            return malformed_payload;
        }
        auto event = domain::OrderEvent::create(
            *header, client_order_id, external, *type, fill_quantity,
            has_price ? std::optional<domain::Price>{domain::Price::from_units(price_units)}
                      : std::nullopt,
            event_time, fill_id);
        if (!event.has_value()) {
            return malformed_payload;
        }
        return event.value();
    } catch (...) {
        return resource_exhausted;
    }
}

JournalResult<JournalEntry> order_event_entry(const domain::OrderEvent& event, domain::Timestamp at,
                                              domain::ProducerId producer) noexcept
{
    auto payload = encode_order_event_record(event);
    if (!payload.has_value()) {
        return payload.failure();
    }
    try {
        return JournalEntry{at, producer, domain::AuditEventType::ORDER_EVENT,
                            std::move(payload).value()};
    } catch (...) {
        return resource_exhausted;
    }
}

JournalResult<std::vector<std::uint8_t>>
encode_order_transition(const domain::OrderTransition& t) noexcept
{
    try {
        const domain::OrderInput& in = t.input;
        const bool reason_expected = t.outcome == domain::TransitionOutcome::INVALID;
        if (!t.client_order_id.is_valid() || !is_one_of(t.from, domain::all_order_states) ||
            !is_one_of(t.to, domain::all_order_states) ||
            !is_one_of(in.event, domain::all_order_transition_events) ||
            (in.resolved_state && !is_one_of(*in.resolved_state, domain::all_order_states)) ||
            !is_one_of(t.outcome, all_transition_outcomes) ||
            t.invalid_reason.has_value() != reason_expected ||
            (t.invalid_reason && !is_one_of(*t.invalid_reason, all_invalid_reasons))) {
            return invalid_entry;
        }
        std::vector<std::uint8_t> out;
        out.reserve(order_transition_payload_bytes);
        out.push_back(order_transition_format_version);
        put_u64(out, t.client_order_id.value());
        out.push_back(static_cast<std::uint8_t>(t.from));
        out.push_back(static_cast<std::uint8_t>(t.to));
        out.push_back(static_cast<std::uint8_t>(in.event));
        put_i64(out, in.at.nanoseconds_since_epoch());
        put_flag(out, in.fill_quantity.has_value());
        put_i64(out, in.fill_quantity ? in.fill_quantity->value() : 0);
        put_flag(out, in.reported_filled.has_value());
        put_i64(out, in.reported_filled ? in.reported_filled->value() : 0);
        put_flag(out, in.resolved_state.has_value());
        out.push_back(in.resolved_state ? static_cast<std::uint8_t>(*in.resolved_state) : 0u);
        out.push_back(static_cast<std::uint8_t>(t.outcome));
        put_flag(out, t.invalid_reason.has_value());
        out.push_back(t.invalid_reason ? static_cast<std::uint8_t>(*t.invalid_reason) : 0u);
        put_i64(out, t.cumulative_filled.value());
        return out;
    } catch (...) {
        return resource_exhausted;
    }
}

JournalResult<domain::OrderTransition>
decode_order_transition(std::span<const std::uint8_t> payload) noexcept
{
    PayloadReader in{payload};
    if (in.u8() != order_transition_format_version) {
        return malformed_payload;
    }
    const domain::OrderId client_order_id{in.u64()};
    const auto from = enum_from(in.u8(), domain::all_order_states);
    const auto to = enum_from(in.u8(), domain::all_order_states);
    const auto event = enum_from(in.u8(), domain::all_order_transition_events);
    const domain::Timestamp at{in.i64()};
    const bool has_fill = in.flag();
    const std::int64_t fill = in.i64();
    const bool has_reported = in.flag();
    const std::int64_t reported = in.i64();
    const bool has_resolved = in.flag();
    const std::uint8_t resolved_raw = in.u8();
    const auto outcome = enum_from(in.u8(), all_transition_outcomes);
    const bool has_reason = in.flag();
    const std::uint8_t reason_raw = in.u8();
    const domain::Quantity cumulative{in.i64()};
    if (!has_fill) {
        in.expect_zero(static_cast<std::uint64_t>(fill));
    }
    if (!has_reported) {
        in.expect_zero(static_cast<std::uint64_t>(reported));
    }
    if (!has_resolved) {
        in.expect_zero(resolved_raw);
    }
    if (!has_reason) {
        in.expect_zero(reason_raw);
    }
    const auto resolved = enum_from(resolved_raw, domain::all_order_states);
    const auto reason = enum_from(reason_raw, all_invalid_reasons);
    if (!in.at_end() || !client_order_id.is_valid() || !from || !to || !event || !outcome ||
        (has_resolved && !resolved) || (has_reason && !reason) ||
        has_reason != (*outcome == domain::TransitionOutcome::INVALID)) {
        return malformed_payload;
    }
    const domain::OrderInput input{
        *event,
        at,
        has_fill ? std::optional<domain::Quantity>{domain::Quantity{fill}} : std::nullopt,
        has_reported ? std::optional<domain::Quantity>{domain::Quantity{reported}} : std::nullopt,
        has_resolved ? resolved : std::nullopt,
    };
    return domain::OrderTransition{client_order_id, *from,    *to,
                                   input,           *outcome, has_reason ? reason : std::nullopt,
                                   cumulative};
}

JournalResult<JournalEntry> order_transition_entry(const domain::OrderTransition& transition,
                                                   domain::Timestamp at,
                                                   domain::ProducerId producer) noexcept
{
    auto payload = encode_order_transition(transition);
    if (!payload.has_value()) {
        return payload.failure();
    }
    try {
        return JournalEntry{at, producer, order_transition_type(transition),
                            std::move(payload).value()};
    } catch (...) {
        return resource_exhausted;
    }
}

JournalResult<std::vector<std::uint8_t>>
encode_duplicate_suppressed(const DuplicateSuppressedRecord& record) noexcept
{
    try {
        if (!record.client_order_id.is_valid() || !domain::is_fill(record.event_type)) {
            return invalid_entry;
        }
        std::vector<std::uint8_t> out;
        out.push_back(duplicate_suppressed_format_version);
        put_u64(out, record.client_order_id.value());
        put_text(out, record.venue_fill_id.view());
        put_header(out, record.event_header);
        out.push_back(static_cast<std::uint8_t>(record.event_type));
        put_i64(out, record.at.nanoseconds_since_epoch());
        return out;
    } catch (...) {
        return resource_exhausted;
    }
}

JournalResult<DuplicateSuppressedRecord>
decode_duplicate_suppressed(std::span<const std::uint8_t> payload) noexcept
{
    try {
        PayloadReader in{payload};
        if (in.u8() != duplicate_suppressed_format_version) {
            return malformed_payload;
        }
        const domain::OrderId client_order_id{in.u64()};
        const auto fill_id = domain::VenueFillId::create(in.text());
        const auto header = read_header(in);
        const auto type = enum_from(in.u8(), all_order_event_types);
        const domain::Timestamp at{in.i64()};
        if (!in.at_end() || !client_order_id.is_valid() || !fill_id || !header || !type ||
            !domain::is_fill(*type)) {
            return malformed_payload;
        }
        return DuplicateSuppressedRecord{client_order_id, *fill_id, *header, *type, at};
    } catch (...) {
        return resource_exhausted;
    }
}

JournalResult<JournalEntry> duplicate_suppressed_entry(const DuplicateSuppressedRecord& record,
                                                       domain::ProducerId producer) noexcept
{
    auto payload = encode_duplicate_suppressed(record);
    if (!payload.has_value()) {
        return payload.failure();
    }
    try {
        return JournalEntry{record.at, producer, domain::AuditEventType::DUPLICATE_SUPPRESSED,
                            std::move(payload).value()};
    } catch (...) {
        return resource_exhausted;
    }
}

// ---------------------------------------------------------------------------
// Monotonic record time (TPLAT-067)
// ---------------------------------------------------------------------------

namespace {

// A type a CLOCK_REGRESSION record may name: defined, and not itself.
bool is_regression_entry_type(domain::AuditEventType type) noexcept
{
    return is_defined(type) && type != domain::AuditEventType::CLOCK_REGRESSION;
}

}  // namespace

JournalResult<std::vector<std::uint8_t>>
encode_clock_regression(const ClockRegressionRecord& record) noexcept
{
    try {
        if (!(record.observed < record.recorded_at) ||
            !is_regression_entry_type(record.entry_type)) {
            return invalid_entry;
        }
        std::vector<std::uint8_t> out;
        out.reserve(clock_regression_payload_bytes);
        out.push_back(clock_regression_format_version);
        put_i64(out, record.observed.nanoseconds_since_epoch());
        put_i64(out, record.recorded_at.nanoseconds_since_epoch());
        out.push_back(static_cast<std::uint8_t>(record.entry_type));
        return out;
    } catch (...) {
        return resource_exhausted;
    }
}

JournalResult<ClockRegressionRecord>
decode_clock_regression(std::span<const std::uint8_t> payload) noexcept
{
    PayloadReader in{payload};
    if (in.u8() != clock_regression_format_version) {
        return malformed_payload;
    }
    const domain::Timestamp observed{in.i64()};
    const domain::Timestamp recorded_at{in.i64()};
    const auto type = static_cast<domain::AuditEventType>(in.u8());
    if (!in.at_end() || !(observed < recorded_at) || !is_regression_entry_type(type)) {
        return malformed_payload;
    }
    return ClockRegressionRecord{observed, recorded_at, type};
}

JournalResult<std::vector<JournalEntry>>
time_ordered_entries(std::optional<domain::Timestamp> previous, const JournalEntry& entry) noexcept
{
    try {
        if (!entry.producer.is_valid() || !is_regression_entry_type(entry.type) ||
            entry.payload.size() > max_payload_bytes) {
            return invalid_entry;
        }
        std::vector<JournalEntry> out;
        if (!previous || !(entry.timestamp < *previous)) {
            out.push_back(entry);
            return out;
        }
        auto evidence =
            encode_clock_regression(ClockRegressionRecord{entry.timestamp, *previous, entry.type});
        if (!evidence.has_value()) {
            return evidence.failure();
        }
        out.reserve(2);
        out.push_back(JournalEntry{*previous, entry.producer,
                                   domain::AuditEventType::CLOCK_REGRESSION,
                                   std::move(evidence).value()});
        out.push_back(JournalEntry{*previous, entry.producer, entry.type, entry.payload});
        return out;
    } catch (...) {
        return resource_exhausted;
    }
}

JournalResult<TimeOrderReport> check_time_order(const std::vector<JournalRecord>& records) noexcept
{
    TimeOrderReport report{0, 0, 0};
    for (std::size_t i = 0; i < records.size(); ++i) {
        const JournalRecord& rec = records[i];
        if (i > 0 && rec.timestamp < records[i - 1].timestamp) {
            ++report.backward_steps;
            if (report.first_backward == 0) {
                report.first_backward = rec.sequence.value();
            }
        }
        if (rec.type != domain::AuditEventType::CLOCK_REGRESSION) {
            continue;
        }
        const JournalFailure malformed{JournalError::MALFORMED_RECORD, rec.sequence.value(), 0};
        const auto evidence = decode_clock_regression(std::span<const std::uint8_t>{rec.payload});
        if (!evidence.has_value() || !(evidence.value().recorded_at == rec.timestamp) ||
            i + 1 >= records.size()) {
            return malformed;
        }
        const JournalRecord& next = records[i + 1];
        if (!(next.producer == rec.producer) || next.type != evidence.value().entry_type ||
            !(next.timestamp == rec.timestamp)) {
            return malformed;
        }
        ++report.clock_regressions;
    }
    return report;
}

}  // namespace trading_platform::audit
