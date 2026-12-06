// Unit tests for SHA-256, the hash-chained audit journal, the in-memory fake,
// and the file journal adapter (TPLAT-014), and monotonic record time across
// backward clock steps (TPLAT-067). Self-contained and offline; no external
// test framework.
//
// Usage: audit_journal_test <repository root> <scratch directory>
// The repository root is used to scan the audit_api headers and sources for
// I/O and ambient time. Journal files are written only in the subdirectory
// "audit_journal_test.tmp" of the scratch directory, which the test deletes
// and recreates. Checks are runtime code and are unaffected by NDEBUG
// (ADR-0002 decision 7).

#include <trading_platform/adapters/file_journal.hpp>
#include <trading_platform/audit/journal.hpp>
#include <trading_platform/audit/memory_journal.hpp>
#include <trading_platform/audit/sha256.hpp>
#include <trading_platform/domain/contracts.hpp>
#include <trading_platform/domain/primitives.hpp>
#include <trading_platform/domain/trading_state_machine.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <limits>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

namespace a = trading_platform::audit;
namespace ad = trading_platform::adapters;
namespace d = trading_platform::domain;

namespace {

using Error = a::JournalError;
using Bytes = std::vector<std::uint8_t>;

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

constexpr std::uint8_t hex_nibble(char c)
{
    return static_cast<std::uint8_t>(c <= '9' ? c - '0' : c - 'a' + 10);
}

constexpr d::Sha256Digest digest(std::string_view hex)
{
    d::Sha256Digest::Bytes bytes{};
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        bytes[i] = static_cast<std::uint8_t>((hex_nibble(hex[2u * i]) << 4u) |
                                             hex_nibble(hex[2u * i + 1u]));
    }
    return d::Sha256Digest{bytes};
}

Bytes bytes_of(std::string_view text)
{
    Bytes out;
    for (const char c : text) {
        out.push_back(static_cast<std::uint8_t>(c));
    }
    return out;
}

// ---------------------------------------------------------------------------
// Compile-time properties
// ---------------------------------------------------------------------------

constexpr std::string_view msg_448 = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
constexpr std::string_view msg_896 = "abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmnhijkl"
                                     "mnoijklmnopjklmnopqklmnopqrlmnopqr"
                                     "smnopqrstnopqrstu";

// FIPS 180-4 / NIST CSRC SHA-256 examples, evaluated by the compiler.
static_assert(a::sha256(std::string_view{""}) ==
              digest("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));
static_assert(a::sha256(std::string_view{"abc"}) ==
              digest("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
static_assert(a::sha256(msg_448) ==
              digest("248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"));
static_assert(a::sha256(msg_896) ==
              digest("cf5b16a778af8380036ce59e7b0492370b249b11e8f07a51afac45037afee9d1"));

static_assert(std::is_abstract_v<a::JournalWriter>);
static_assert(std::is_abstract_v<a::JournalReader>);
static_assert(!std::is_constructible_v<a::JournalWriter>);
static_assert(std::is_base_of_v<a::JournalWriter, a::MemoryJournal>);
static_assert(std::is_base_of_v<a::JournalReader, a::MemoryJournal>);
static_assert(std::is_base_of_v<a::JournalWriter, ad::FileJournal>);
static_assert(std::is_base_of_v<a::JournalReader, ad::FileJournal>);
static_assert(!std::is_copy_constructible_v<ad::FileJournal>);
static_assert(!std::is_default_constructible_v<ad::FileJournal>);
static_assert(std::is_nothrow_move_constructible_v<ad::FileJournal>);
static_assert(std::is_same_v<d::Sha256Digest::Bytes, std::array<std::uint8_t, 32>>);

static_assert(a::record_overhead_bytes == 101);
static_assert(a::body_fixed_bytes == 61);
static_assert(a::is_defined(d::AuditEventType::MARKET_EVENT));
static_assert(a::is_defined(d::AuditEventType::ALERT));
static_assert(a::is_defined(d::AuditEventType::RISK_EVALUATION_INPUT));
static_assert(a::is_defined(d::AuditEventType::BLOCKED_BY_KILL_SWITCH));
static_assert(static_cast<int>(d::AuditEventType::BLOCKED_BY_KILL_SWITCH) == 16);
static_assert(a::is_defined(d::AuditEventType::DUPLICATE_SUPPRESSED));
static_assert(static_cast<int>(d::AuditEventType::DUPLICATE_SUPPRESSED) == 17);
static_assert(a::is_defined(d::AuditEventType::CLOCK_REGRESSION));
static_assert(static_cast<int>(d::AuditEventType::CLOCK_REGRESSION) == 18);
static_assert(!a::is_defined(static_cast<d::AuditEventType>(19)));
static_assert(!a::is_defined(static_cast<d::AuditEventType>(255)));
static_assert(a::clock_regression_format_version == 1);
static_assert(a::clock_regression_payload_bytes == 18);
static_assert(a::JournalHead::genesis().record_count == 0);
static_assert(a::JournalHead::genesis().last_hash.is_zero());

// Journaled numeric values never move.
static_assert(static_cast<int>(Error::INVALID_ENTRY) == 0);
static_assert(static_cast<int>(Error::WRITE_FAILED) == 3);
static_assert(static_cast<int>(Error::JOURNAL_HALTED) == 6);
static_assert(static_cast<int>(Error::CORRUPTED_CHAIN) == 10);
static_assert(static_cast<int>(Error::HEAD_MISMATCH) == 12);
static_assert(a::to_string(Error::CORRUPTED_CHAIN) == "CORRUPTED_CHAIN");
static_assert(a::to_string(Error::SEQUENCE_GAP) == "SEQUENCE_GAP");

// ---------------------------------------------------------------------------
// Minimal test harness
// ---------------------------------------------------------------------------

int g_failures = 0;
int g_checks = 0;

void check(bool condition, std::string_view description)
{
    ++g_checks;
    if (!condition) {
        ++g_failures;
        std::fprintf(stderr, "FAIL: %.*s\n", static_cast<int>(description.size()),
                     description.data());
    }
}

template <typename T> std::optional<Error> error_of(const a::JournalResult<T>& result)
{
    if (result.has_value()) {
        return std::nullopt;
    }
    return result.failure().error;
}

// ---------------------------------------------------------------------------
// Test data
// ---------------------------------------------------------------------------

constexpr std::int64_t base_time = 1'700'000'000'000'000'000;

// Every type a caller may append (CLOCK_REGRESSION is the writer's own).
constexpr std::array<d::AuditEventType, 18> all_event_types{
    d::AuditEventType::MARKET_EVENT,
    d::AuditEventType::MARKET_STATE,
    d::AuditEventType::STRATEGY_INTENT,
    d::AuditEventType::ORDER_INTENT,
    d::AuditEventType::RISK_DECISION,
    d::AuditEventType::EXECUTION_REQUEST,
    d::AuditEventType::ORDER_EVENT,
    d::AuditEventType::POSITION_SNAPSHOT,
    d::AuditEventType::RECONCILIATION_RESULT,
    d::AuditEventType::TRADING_STATE_TRANSITION,
    d::AuditEventType::ORDER_STATE_TRANSITION,
    d::AuditEventType::INVALID_TRANSITION,
    d::AuditEventType::CONFIG_LIFECYCLE,
    d::AuditEventType::OPERATOR_ACTION,
    d::AuditEventType::ALERT,
    d::AuditEventType::RISK_EVALUATION_INPUT,
    d::AuditEventType::BLOCKED_BY_KILL_SWITCH,
    d::AuditEventType::DUPLICATE_SUPPRESSED,
};

// Deterministic synthetic entry; entry 0 has an empty payload.
a::JournalEntry make_entry(std::size_t i)
{
    Bytes payload((i * 7u) % 53u);
    for (std::size_t k = 0; k < payload.size(); ++k) {
        payload[k] = static_cast<std::uint8_t>((i * 31u + k * 17u) & 0xFFu);
    }
    return a::JournalEntry{
        d::Timestamp{base_time + static_cast<std::int64_t>(i) * 1'000'000},
        d::ProducerId{100u + i % 3u},
        all_event_types[i % all_event_types.size()],
        std::move(payload),
    };
}

std::vector<a::JournalEntry> make_entries(std::size_t first, std::size_t count)
{
    std::vector<a::JournalEntry> entries;
    for (std::size_t i = first; i < first + count; ++i) {
        entries.push_back(make_entry(i));
    }
    return entries;
}

// A journal built with encode_next_record, with the position of each record.
struct Built {
    Bytes bytes;
    std::vector<std::size_t> offsets;
    std::vector<std::size_t> sizes;
    std::vector<a::JournalRecord> records;
    a::JournalHead head = a::JournalHead::genesis();

    Bytes record_bytes(std::size_t k) const
    {
        const auto begin = bytes.begin() + static_cast<std::ptrdiff_t>(offsets[k]);
        return Bytes(begin, begin + static_cast<std::ptrdiff_t>(sizes[k]));
    }
};

Built build(const std::vector<a::JournalEntry>& entries)
{
    Built b;
    for (const auto& entry : entries) {
        auto encoded = a::encode_next_record(b.head, entry);
        check(encoded.has_value(), "test journal entry encodes");
        if (!encoded.has_value()) {
            break;
        }
        const a::EncodedRecord& r = encoded.value();
        b.offsets.push_back(b.bytes.size());
        b.sizes.push_back(r.bytes.size());
        b.bytes.insert(b.bytes.end(), r.bytes.begin(), r.bytes.end());
        b.records.push_back(r.record);
        b.head = r.head_after;
    }
    return b;
}

Bytes concat(const std::vector<Bytes>& parts)
{
    Bytes out;
    for (const auto& part : parts) {
        out.insert(out.end(), part.begin(), part.end());
    }
    return out;
}

std::optional<Error> verify_error(const Bytes& bytes,
                                  std::optional<a::JournalHead> expected = std::nullopt)
{
    return error_of(a::verify_journal(std::span<const std::uint8_t>{bytes}, expected));
}

// Recomputes the stored hash of the single record in `record` after its body
// was edited, so that only the post-hash field checks can reject it.
void rehash_single_record(Bytes& record)
{
    const std::size_t body_length = record.size() - a::record_overhead_bytes + a::body_fixed_bytes;
    const auto hash = a::sha256(std::span<const std::uint8_t>{record}.subspan(8, body_length));
    for (std::size_t i = 0; i < 32u; ++i) {
        record[8u + body_length + i] = hash->bytes()[i];
    }
}

// ---------------------------------------------------------------------------
// SHA-256
// ---------------------------------------------------------------------------

void test_sha256_vectors()
{
    struct Vector {
        std::string_view name;
        Bytes message;
        d::Sha256Digest expected;
    };
    // FIPS 180-4 / NIST CSRC examples and NIST CAVP SHA256ShortMsg entries.
    const std::vector<Vector> vectors{
        {"empty string", Bytes{},
         digest("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855")},
        {"\"abc\"", bytes_of("abc"),
         digest("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad")},
        {"448-bit two-block message", bytes_of(msg_448),
         digest("248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1")},
        {"896-bit two-block message", bytes_of(msg_896),
         digest("cf5b16a778af8380036ce59e7b0492370b249b11e8f07a51afac45037afee9d1")},
        {"CAVP ShortMsg Len=8 (d3)", Bytes{0xd3},
         digest("28969cdfa74a12c82f3bad960b0b000aca2ac329deea5c2328ebc6f2ba9802c1")},
        {"CAVP ShortMsg Len=16 (11af)", Bytes{0x11, 0xaf},
         digest("5ca7133fa735326081558ac312c620eeca9970d1e70a4b95533d956f072d1f98")},
    };
    for (const auto& v : vectors) {
        check(a::sha256(std::span<const std::uint8_t>{v.message}) == v.expected,
              "SHA-256 known answer: " + std::string{v.name});
    }

    const std::string million_a(1'000'000, 'a');
    check(a::sha256(million_a) ==
              digest("cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"),
          "SHA-256 known answer: one million 'a'");

    // Padding boundaries around one and two 64-byte blocks. Reference digests
    // from an independent implementation (Python hashlib).
    const std::vector<std::pair<std::size_t, std::string_view>> boundaries{
        {55, "9f4390f8d30c2dd92ec9f095b65e2b9ae9b0a925a5258e241c9f1e910f734318"},
        {56, "b35439a4ac6f0948b6d6f9e3c6af0f5f590ce20f1bde7090ef7970686ec6738a"},
        {57, "f13b2d724659eb3bf47f2dd6af1accc87b81f09f59f2b75e5c0bed6589dfe8c6"},
        {63, "7d3e74a05d7db15bce4ad9ec0658ea98e3f06eeecf16b4c6fff2da457ddc2f34"},
        {64, "ffe054fe7ae0cb6dc65c3af9b61d5209f439851db43d0ba5997337df154668eb"},
        {65, "635361c48bb9eab14198e76ea8ab7f1a41685d6ad62aa9146d301d4f17eb0ae0"},
        {119, "31eba51c313a5c08226adf18d4a359cfdfd8d2e816b13f4af952f7ea6584dcfb"},
        {120, "2f3d335432c70b580af0e8e1b3674a7c020d683aa5f73aaaedfdc55af904c21c"},
        {127, "c57e9278af78fa3cab38667bef4ce29d783787a2f731d4e12200270f0c32320a"},
        {128, "6836cf13bac400e9105071cd6af47084dfacad4e5e302c94bfed24e013afb73e"},
    };
    for (const auto& [length, hex] : boundaries) {
        check(a::sha256(std::string(length, 'a')) == digest(hex),
              "SHA-256 padding boundary: " + std::to_string(length) + " x 'a'");
    }

    // Incremental hashing equals one-shot hashing at every split point.
    const Bytes message = bytes_of(msg_896);
    const auto whole = a::sha256(std::span<const std::uint8_t>{message});
    for (std::size_t split = 0; split <= message.size(); ++split) {
        a::Sha256 hasher;
        hasher.update(std::span<const std::uint8_t>{message}.first(split));
        hasher.update(std::span<const std::uint8_t>{message}.subspan(split));
        check(hasher.finish() == whole, "split at " + std::to_string(split) + " equals one-shot");
    }
    a::Sha256 bytewise;
    for (const std::uint8_t byte : message) {
        bytewise.update(std::span<const std::uint8_t>{&byte, 1});
    }
    check(bytewise.finish() == whole, "byte-at-a-time equals one-shot");

    // Misuse after finish() fails instead of producing a digest.
    a::Sha256 twice;
    twice.update(std::string_view{"abc"});
    check(twice.finish().has_value(), "first finish() returns a digest");
    check(!twice.finish().has_value(), "second finish() returns nullopt");
    a::Sha256 late;
    check(late.finish().has_value(), "finish() of an empty message returns a digest");
    late.update(std::string_view{"x"});
    check(!late.finish().has_value(), "update() after finish() fails the hasher");

    // Checked message length (FIPS 180-4: at most 2^64 - 1 bits).
    using a::detail::checked_message_length;
    constexpr std::uint64_t max = a::detail::sha256_max_message_bytes;
    check(max == (std::uint64_t{1} << 61) - 1u, "length limit is 2^61 - 1 bytes");
    check(checked_message_length(max, 0) == max, "length at the limit is accepted");
    check(checked_message_length(0, max) == max, "single addition to the limit is accepted");
    check(!checked_message_length(max, 1), "one byte past the limit is rejected");
    check(!checked_message_length(1, max), "one byte past the limit is rejected (other order)");
    check(!checked_message_length(0, std::numeric_limits<std::uint64_t>::max()),
          "2^64 - 1 bytes is rejected without wrapping");
    check(!checked_message_length(max, max), "limit + limit is rejected");
}

// ---------------------------------------------------------------------------
// Record encoding
// ---------------------------------------------------------------------------

std::uint64_t le_u64(const Bytes& b, std::size_t offset)
{
    std::uint64_t v = 0;
    for (std::size_t i = 0; i < 8u; ++i) {
        v |= std::uint64_t{b[offset + i]} << (8u * i);
    }
    return v;
}

std::uint32_t le_u32(const Bytes& b, std::size_t offset)
{
    std::uint32_t v = 0;
    for (std::size_t i = 0; i < 4u; ++i) {
        v |= std::uint32_t{b[offset + i]} << (8u * i);
    }
    return v;
}

void test_record_encoding()
{
    const a::JournalEntry entry{d::Timestamp{-5}, d::ProducerId{0x0102030405060708u},
                                d::AuditEventType::RISK_DECISION, bytes_of("payload")};
    const auto encoded = a::encode_next_record(a::JournalHead::genesis(), entry);
    check(encoded.has_value(), "genesis record encodes");
    if (!encoded.has_value()) {
        return;
    }
    const Bytes& b = encoded.value().bytes;
    const a::JournalRecord& r = encoded.value().record;
    const std::size_t n = entry.payload.size();

    check(b.size() == a::record_overhead_bytes + n, "record size is 101 + payload length");
    check(b[0] == 'T' && b[1] == 'P' && b[2] == 'J' && b[3] == '1', "magic is TPJ1");
    check(le_u32(b, 4) == a::body_fixed_bytes + n, "body length field");
    check(le_u64(b, 8) == 1u, "genesis sequence number is 1");
    check(le_u64(b, 16) == static_cast<std::uint64_t>(std::int64_t{-5}),
          "timestamp stored as little-endian two's complement");
    check(le_u64(b, 24) == 0x0102030405060708u, "producer ID stored little-endian");
    check(b[32] == static_cast<std::uint8_t>(d::AuditEventType::RISK_DECISION), "event type byte");
    check(le_u32(b, 33) == n, "payload length field");
    check(Bytes(b.begin() + 37, b.begin() + 37 + static_cast<std::ptrdiff_t>(n)) == entry.payload,
          "payload bytes stored verbatim");
    bool zero_link = true;
    for (std::size_t i = 37 + n; i < 69 + n; ++i) {
        zero_link = zero_link && b[i] == 0;
    }
    check(zero_link, "genesis record links to the all-zero hash");

    // The stored hash is SHA-256 over the body, computed here independently.
    const auto body = std::span<const std::uint8_t>{b}.subspan(8, a::body_fixed_bytes + n);
    const auto expected_hash = a::sha256(body);
    check(expected_hash.has_value(), "body hash computed");
    bool stored_matches = expected_hash.has_value();
    for (std::size_t i = 0; stored_matches && i < 32u; ++i) {
        stored_matches = b[69 + n + i] == expected_hash->bytes()[i];
    }
    check(stored_matches, "stored hash = SHA-256(seq||time||producer||type||len||payload||prev)");

    check(r.sequence == d::SequenceNumber{1}, "record sequence 1");
    check(r.timestamp == entry.timestamp && r.producer == entry.producer && r.type == entry.type &&
              r.payload == entry.payload,
          "record fields copied from the entry");
    check(r.previous_hash.is_zero(), "record previous hash is genesis");
    check(expected_hash.has_value() && r.record_hash == *expected_hash, "record hash field");
    check(encoded.value().head_after == a::JournalHead{1, r.record_hash}, "head after genesis");

    // The next record links to this one.
    const auto second = a::encode_next_record(encoded.value().head_after, make_entry(3));
    check(second.has_value() && second.value().record.sequence == d::SequenceNumber{2} &&
              second.value().record.previous_hash == r.record_hash,
          "second record has sequence 2 and links to the first");

    // Encoding is a pure function of (head, entry).
    const auto again = a::encode_next_record(a::JournalHead::genesis(), entry);
    check(again.has_value() && again.value().bytes == b, "encoding is deterministic");

    // Invalid entries are rejected.
    const auto head = a::JournalHead::genesis();
    auto bad_producer = entry;
    bad_producer.producer = d::ProducerId{0};
    check(error_of(a::encode_next_record(head, bad_producer)) == Error::INVALID_ENTRY,
          "producer ID zero is rejected");
    auto bad_type = entry;
    bad_type.type = static_cast<d::AuditEventType>(19);
    check(error_of(a::encode_next_record(head, bad_type)) == Error::INVALID_ENTRY,
          "undefined event type is rejected");
    auto big = entry;
    big.payload.assign(a::max_payload_bytes + 1u, 0xAB);
    check(error_of(a::encode_next_record(head, big)) == Error::INVALID_ENTRY,
          "payload over 1 MiB is rejected");
    big.payload.pop_back();
    const auto largest = a::encode_next_record(head, big);
    check(largest.has_value(), "payload of exactly 1 MiB is accepted");
    if (largest.has_value()) {
        const auto verified =
            a::verify_journal(std::span<const std::uint8_t>{largest.value().bytes});
        check(verified.has_value() && verified.value().size() == 1u &&
                  verified.value()[0].payload == big.payload,
              "1 MiB record reads back");
    }

    // Sequence numbers never wrap.
    const auto max = std::numeric_limits<std::uint64_t>::max();
    const a::JournalHead full{
        max, digest("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad")};
    check(error_of(a::encode_next_record(full, entry)) == Error::SEQUENCE_EXHAUSTED,
          "sequence 2^64 - 1 is the last one");
    const a::JournalHead almost{max - 1u, full.last_hash};
    const auto last = a::encode_next_record(almost, entry);
    check(last.has_value() && last.value().record.sequence == d::SequenceNumber{max},
          "sequence 2^64 - 1 is accepted");
}

// ---------------------------------------------------------------------------
// Append and replay
// ---------------------------------------------------------------------------

void test_memory_journal_replay()
{
    a::MemoryJournal journal;
    check(journal.head() == a::JournalHead::genesis(), "new journal is at genesis");
    const auto empty = journal.read_all();
    check(empty.has_value() && empty.value().empty(), "empty journal reads back empty");
    check(a::verify_journal(std::span<const std::uint8_t>{}).has_value(),
          "zero bytes is a valid empty journal");

    const auto entries = make_entries(0, 40);
    std::vector<a::JournalRecord> appended;
    for (const auto& entry : entries) {
        auto record = journal.append(entry);
        check(record.has_value(), "append succeeds");
        if (!record.has_value()) {
            return;
        }
        const d::Sha256Digest previous =
            appended.empty() ? d::Sha256Digest::zero() : appended.back().record_hash;
        check(record.value().sequence.value() == appended.size() + 1u,
              "sequence numbers are 1, 2, 3, ...");
        check(record.value().previous_hash == previous, "each record links to the one before");
        check(journal.head() == a::JournalHead{appended.size() + 1u, record.value().record_hash},
              "head follows the last record");
        appended.push_back(std::move(record).value());
    }
    check(!journal.halted(), "journal not halted after successful appends");

    const auto replay = journal.read_all();
    check(replay.has_value(), "journal verifies");
    check(replay.has_value() && replay.value() == appended,
          "replay reads back exactly the appended records");
    for (std::size_t i = 0; replay.has_value() && i < replay.value().size(); ++i) {
        const auto& r = replay.value()[i];
        check(r.timestamp == entries[i].timestamp && r.producer == entries[i].producer &&
                  r.type == entries[i].type && r.payload == entries[i].payload,
              "replayed record " + std::to_string(i + 1) + " equals its entry");
    }

    // Bit-for-bit: re-encoding the replayed records reproduces the bytes.
    if (replay.has_value()) {
        std::vector<a::JournalEntry> replayed_entries;
        for (const auto& r : replay.value()) {
            replayed_entries.push_back(a::JournalEntry{r.timestamp, r.producer, r.type, r.payload});
        }
        check(build(replayed_entries).bytes == journal.bytes(),
              "re-encoding the replay reproduces the journal bytes");
    }

    // Determinism: a second journal with the same entries has the same bytes.
    a::MemoryJournal twin;
    for (const auto& entry : entries) {
        check(twin.append(entry).has_value(), "twin append succeeds");
    }
    check(twin.bytes() == journal.bytes(), "same entries give identical journal bytes");
    check(build(entries).bytes == journal.bytes(), "MemoryJournal bytes equal encode_next_record");
}

// ---------------------------------------------------------------------------
// Tamper detection
// ---------------------------------------------------------------------------

void test_tamper_detection()
{
    const auto entries = make_entries(1, 3);  // Payloads of 7, 14, and 21 bytes.
    const Built b = build(entries);
    check(b.records.size() == 3u, "three-record journal built");
    if (b.records.size() != 3u) {
        return;
    }
    check(!verify_error(b.bytes).has_value(), "untampered journal verifies");

    // Every single-byte change anywhere fails verification. A change inside a
    // body or a stored hash is CORRUPTED_CHAIN at that record.
    int corrupted_chain = 0;
    for (std::size_t k = 0; k < 3u; ++k) {
        const std::size_t begin = b.offsets[k];
        const std::size_t end = begin + b.sizes[k];
        for (std::size_t p = begin; p < end; ++p) {
            for (const std::uint8_t mask :
                 {std::uint8_t{0x01}, std::uint8_t{0x80}, std::uint8_t{0xFF}}) {
                Bytes tampered = b.bytes;
                tampered[p] = static_cast<std::uint8_t>(tampered[p] ^ mask);
                const auto result = a::verify_journal(std::span<const std::uint8_t>{tampered});
                const std::string where = "record " + std::to_string(k + 1) + " byte " +
                                          std::to_string(p - begin) + " mask " +
                                          std::to_string(mask);
                check(!result.has_value(), "single-byte change detected: " + where);
                if (result.has_value()) {
                    continue;
                }
                if (p - begin < 4u) {
                    check(result.failure().error == Error::MALFORMED_RECORD,
                          "changed magic is MALFORMED_RECORD: " + where);
                } else if (p - begin >= 8u) {
                    check(result.failure().error == Error::CORRUPTED_CHAIN &&
                              result.failure().record_number == k + 1u &&
                              result.failure().byte_offset == begin,
                          "changed body or hash is CORRUPTED_CHAIN at its record: " + where);
                    ++corrupted_chain;
                }
            }
        }
    }
    check(corrupted_chain > 0, "body and hash mutations were exercised");

    // The fields named by the ticket, in the middle record.
    const std::size_t r2 = b.offsets[1];
    const std::size_t n2 = entries[1].payload.size();
    const std::vector<std::pair<std::string_view, std::size_t>> fields{
        {"sequence", r2 + 8},
        {"timestamp", r2 + 16},
        {"producer", r2 + 24},
        {"event type", r2 + 32},
        {"payload length", r2 + 33},
        {"payload", r2 + 37},
        {"previous hash", r2 + 37 + n2},
        {"record hash", r2 + 69 + n2},
    };
    for (const auto& [name, position] : fields) {
        Bytes tampered = b.bytes;
        tampered[position] = static_cast<std::uint8_t>(tampered[position] ^ 0x01u);
        check(verify_error(tampered) == Error::CORRUPTED_CHAIN,
              "one-bit change in " + std::string{name} + " is CORRUPTED_CHAIN");
    }

    // Rewriting record 2 with a valid hash of its own breaks record 3's link.
    auto forged_entry = entries[1];
    forged_entry.payload[0] = static_cast<std::uint8_t>(forged_entry.payload[0] ^ 0x01u);
    const auto head_after_1 = a::JournalHead{1, b.records[0].record_hash};
    const auto forged = a::encode_next_record(head_after_1, forged_entry);
    check(forged.has_value(), "forged record encodes");
    if (forged.has_value()) {
        const Bytes spliced = concat({b.record_bytes(0), forged.value().bytes, b.record_bytes(2)});
        const auto result = a::verify_journal(std::span<const std::uint8_t>{spliced});
        check(!result.has_value() && result.failure().error == Error::CORRUPTED_CHAIN &&
                  result.failure().record_number == 3u,
              "re-hashed record 2 is detected by record 3's previous-hash link");

        // Known limit: rewriting every record from 2 on verifies from the data
        // alone, but not against the known head.
        const auto forged_3 = a::encode_next_record(forged.value().head_after, entries[2]);
        check(forged_3.has_value(), "forged tail encodes");
        if (forged_3.has_value()) {
            const Bytes rewritten =
                concat({b.record_bytes(0), forged.value().bytes, forged_3.value().bytes});
            check(!verify_error(rewritten).has_value(),
                  "full tail rewrite verifies without a known head (unkeyed chain; documented)");
            check(verify_error(rewritten, b.head) == Error::HEAD_MISMATCH,
                  "full tail rewrite is HEAD_MISMATCH against the known head");
        }
    }

    // Field checks after the hash: a record re-hashed with an invalid field.
    {
        Bytes record = b.record_bytes(0);
        for (std::size_t i = 24; i < 32u; ++i) {
            record[i] = 0;  // Producer ID zero.
        }
        rehash_single_record(record);
        check(verify_error(record) == Error::MALFORMED_RECORD,
              "re-hashed record with producer ID zero is MALFORMED_RECORD");
    }
    {
        Bytes record = b.record_bytes(0);
        record[32] = 19;  // Undefined event type.
        rehash_single_record(record);
        check(verify_error(record) == Error::MALFORMED_RECORD,
              "re-hashed record with an undefined event type is MALFORMED_RECORD");
    }
    {
        Bytes record = b.record_bytes(0);
        record[33] = static_cast<std::uint8_t>(record[33] + 1u);  // Payload length off by one.
        rehash_single_record(record);
        check(verify_error(record) == Error::MALFORMED_RECORD,
              "re-hashed record with an inconsistent payload length is MALFORMED_RECORD");
    }
    {
        Bytes record = b.record_bytes(0);
        record[4] = 60;  // Body length below the fixed part.
        record[5] = record[6] = record[7] = 0;
        check(verify_error(record) == Error::MALFORMED_RECORD,
              "body length 60 is MALFORMED_RECORD");
        record[4] = 0xFF;
        record[5] = record[6] = record[7] = 0xFF;
        check(verify_error(record) == Error::MALFORMED_RECORD,
              "body length 2^32 - 1 is MALFORMED_RECORD");
    }
}

// ---------------------------------------------------------------------------
// Missing, repeated, reordered, and truncated records
// ---------------------------------------------------------------------------

void test_sequence_and_truncation()
{
    const Built b = build(make_entries(1, 3));
    if (b.records.size() != 3u) {
        check(false, "three-record journal built");
        return;
    }
    const Bytes r1 = b.record_bytes(0);
    const Bytes r2 = b.record_bytes(1);
    const Bytes r3 = b.record_bytes(2);

    auto expect = [](const Bytes& bytes, Error error, std::uint64_t record_number,
                     std::string_view description) {
        const auto result = a::verify_journal(std::span<const std::uint8_t>{bytes});
        check(!result.has_value() && result.failure().error == error &&
                  result.failure().record_number == record_number,
              description);
    };
    expect(concat({r1, r3}), Error::SEQUENCE_GAP, 2, "missing middle record is SEQUENCE_GAP");
    expect(concat({r2, r3}), Error::SEQUENCE_GAP, 1, "missing first record is SEQUENCE_GAP");
    expect(concat({r1, r2, r2, r3}), Error::SEQUENCE_GAP, 3, "repeated record is SEQUENCE_GAP");
    expect(concat({r1, r3, r2}), Error::SEQUENCE_GAP, 2, "reordered records are SEQUENCE_GAP");
    expect(concat({r1, r1}), Error::SEQUENCE_GAP, 2, "replayed genesis record is SEQUENCE_GAP");

    // A record with a valid hash that skips a sequence number.
    const a::JournalHead skipping{2, b.records[0].record_hash};
    const auto skipped = a::encode_next_record(skipping, make_entry(9));
    check(skipped.has_value(), "sequence-skipping record encodes");
    if (skipped.has_value()) {
        expect(concat({r1, skipped.value().bytes}), Error::SEQUENCE_GAP, 2,
               "self-consistent record with sequence 3 after 1 is SEQUENCE_GAP");
    }

    // A self-consistent first record that does not link to the genesis hash.
    const a::JournalHead not_genesis{0, b.records[2].record_hash};
    const auto unlinked = a::encode_next_record(not_genesis, make_entry(1));
    check(unlinked.has_value(), "unlinked first record encodes");
    if (unlinked.has_value()) {
        expect(unlinked.value().bytes, Error::CORRUPTED_CHAIN, 1,
               "first record not linked to the genesis hash is CORRUPTED_CHAIN");
        expect(concat({unlinked.value().bytes, r2, r3}), Error::CORRUPTED_CHAIN, 1,
               "journal starting with an unlinked record is CORRUPTED_CHAIN");
    }

    // Truncation inside a record is always detected.
    for (std::size_t length = 1; length < b.bytes.size(); ++length) {
        bool boundary = false;
        for (const std::size_t offset : b.offsets) {
            boundary = boundary || offset == length;
        }
        if (boundary) {
            continue;
        }
        const Bytes cut(b.bytes.begin(), b.bytes.begin() + static_cast<std::ptrdiff_t>(length));
        check(verify_error(cut) == Error::TRUNCATED_RECORD,
              "cut at byte " + std::to_string(length) + " is TRUNCATED_RECORD");
    }

    // Truncation at a record boundary needs the known head.
    const Bytes dropped_last = concat({r1, r2});
    check(!verify_error(dropped_last).has_value(),
          "dropping the last record verifies without a known head (documented limit)");
    const auto dropped = a::verify_journal(std::span<const std::uint8_t>{dropped_last}, b.head);
    check(!dropped.has_value() && dropped.failure().error == Error::HEAD_MISMATCH &&
              dropped.failure().record_number == 3u,
          "dropping the last record is HEAD_MISMATCH against the known head");
    check(verify_error(Bytes{}, b.head) == Error::HEAD_MISMATCH,
          "an emptied journal is HEAD_MISMATCH against the known head");
    check(!verify_error(b.bytes, b.head).has_value(), "journal contains its own head");
    check(!verify_error(b.bytes, a::JournalHead{2, b.records[1].record_hash}).has_value(),
          "journal contains an earlier head (later records may follow)");
    check(verify_error(b.bytes, a::JournalHead{2, b.records[2].record_hash}) ==
              Error::HEAD_MISMATCH,
          "wrong hash for a known head is HEAD_MISMATCH");
    check(!verify_error(b.bytes, a::JournalHead::genesis()).has_value(),
          "genesis head is contained in every journal");

    // Trailing bytes after the last record.
    check(verify_error(concat({b.bytes, Bytes{0, 0, 0}})) == Error::TRUNCATED_RECORD,
          "three trailing bytes are TRUNCATED_RECORD");
    check(verify_error(concat({b.bytes, Bytes(8, 0)})) == Error::MALFORMED_RECORD,
          "eight trailing zero bytes are MALFORMED_RECORD");
}

// ---------------------------------------------------------------------------
// Write failures halt the journal and the trading state
// ---------------------------------------------------------------------------

// A machine brought to PAPER or SHADOW through the documented start-up path.
d::TradingStateMachine machine_in(d::GlobalTradingState mode)
{
    using E = d::TradingEvent;
    auto m = d::TradingStateMachine::start(d::StartupMode::MARKET_DATA, d::Timestamp{base_time});
    const d::Timestamp t{base_time + 1};
    static_cast<void>(m.apply(d::TradingInput::signal(E::CONFIG_LOADED, t)));
    static_cast<void>(m.apply(d::TradingInput::signal(E::SELF_TESTS_PASSED, t)));
    static_cast<void>(m.apply(d::TradingInput::signal(E::WARMUP_COMPLETE, t)));
    static_cast<void>(m.apply(d::TradingInput::signal(E::RECONCILIATION_MATCH, t)));
    static_cast<void>(
        m.apply(d::TradingInput::mode_request(E::HUMAN_ENABLE, d::OperatorId{7}, mode, t)));
    check(m.state() == mode, "trading state machine reaches the operating mode");
    return m;
}

// Applies the journal failure to a machine in `mode`; it must reach HALTED.
void check_halts(d::GlobalTradingState mode, const a::JournalFailure& failure,
                 std::string_view description)
{
    auto m = machine_in(mode);
    const auto transition = m.apply(
        d::TradingInput::trigger(a::fail_closed_cause(failure), d::Timestamp{base_time + 2}));
    check(transition.outcome == d::TradingTransitionOutcome::APPLIED &&
              m.state() == d::GlobalTradingState::HALTED,
          std::string{description} + " -> HALTED");
}

void test_memory_write_failures()
{
    struct Case {
        a::MemoryFault fault;
        Error error;
        std::string_view name;
    };
    const std::vector<Case> cases{
        {a::MemoryFault::WRITE_FAILED, Error::WRITE_FAILED, "write error"},
        {a::MemoryFault::PARTIAL_WRITE, Error::WRITE_FAILED, "partial write"},
        {a::MemoryFault::SYNC_FAILED, Error::SYNC_FAILED, "sync failure"},
    };
    for (const auto& c : cases) {
        const std::string name{c.name};
        a::MemoryJournal journal;
        check(journal.append(make_entry(1)).has_value() &&
                  journal.append(make_entry(2)).has_value(),
              name + ": two records appended");
        const a::JournalHead before = journal.head();
        const Bytes bytes_before = journal.bytes();

        journal.fail_next_append(c.fault);
        const auto failed = journal.append(make_entry(3));
        check(!failed.has_value(), name + ": append reports failure (no exception)");
        if (failed.has_value()) {
            continue;
        }
        check(failed.failure().error == c.error && failed.failure().record_number == 3u,
              name + ": failure names the error and record 3");
        check(journal.halted(), name + ": journal halts");
        check(journal.head() == before, name + ": head does not advance");
        const auto later = journal.append(make_entry(4));
        check(error_of(later) == Error::JOURNAL_HALTED, name + ": later appends are refused");
        check(a::fail_closed_cause(failed.failure()) == d::FailClosedCause::JOURNAL_WRITE_FAILURE,
              name + ": fail-closed cause is JOURNAL_WRITE_FAILURE");
        check_halts(d::GlobalTradingState::PAPER, failed.failure(), name + " in PAPER");
        check_halts(d::GlobalTradingState::SHADOW, failed.failure(), name + " in SHADOW");

        const auto read = journal.read_all();
        switch (c.fault) {
        case a::MemoryFault::WRITE_FAILED:
            check(journal.bytes() == bytes_before, name + ": nothing stored");
            check(read.has_value() && read.value().size() == 2u, name + ": two records read back");
            break;
        case a::MemoryFault::PARTIAL_WRITE:
            check(error_of(read) == Error::TRUNCATED_RECORD && read.failure().record_number == 3u,
                  name + ": torn record 3 is TRUNCATED_RECORD on read");
            break;
        case a::MemoryFault::SYNC_FAILED:
            // The record reached storage but was never confirmed: it may be
            // read back, after the confirmed head.
            check(read.has_value() && read.value().size() == 3u,
                  name + ": unconfirmed record 3 reads back after the head");
            break;
        }
    }

    // An invalid entry is an append failure too: it halts the journal.
    a::MemoryJournal journal;
    a::JournalEntry bad = make_entry(1);
    bad.producer = d::ProducerId{0};
    const auto rejected = journal.append(bad);
    check(error_of(rejected) == Error::INVALID_ENTRY, "invalid entry is rejected");
    check(journal.halted() && journal.bytes().empty(), "invalid entry halts; nothing stored");
    check(error_of(journal.append(make_entry(1))) == Error::JOURNAL_HALTED,
          "valid entry after a rejected one is refused");
}

// ---------------------------------------------------------------------------
// File journal adapter
// ---------------------------------------------------------------------------

Bytes read_file(const std::filesystem::path& path)
{
    std::ifstream in(path, std::ios::binary);
    std::ostringstream buffer;
    buffer << in.rdbuf();
    return bytes_of(buffer.str());
}

void write_file(const std::filesystem::path& path, const Bytes& bytes)
{
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(bytes.data()),
              static_cast<std::streamsize>(bytes.size()));
    check(static_cast<bool>(out), "test file written");
}

void test_file_journal(const std::filesystem::path& dir)
{
    using ad::FaultPlan;
    using ad::FileFault;
    using ad::FileJournal;

    // Append, read back, and compare with the in-memory journal.
    const auto path = dir / "main.journal";
    const auto entries = make_entries(0, 15);
    a::MemoryJournal reference;
    for (const auto& entry : entries) {
        check(reference.append(entry).has_value(), "reference append");
    }
    {
        auto opened = FileJournal::open(path);
        check(opened.has_value(), "new file journal opens");
        if (!opened.has_value()) {
            return;
        }
        FileJournal& journal = opened.value();
        check(journal.head() == a::JournalHead::genesis(), "new file journal is at genesis");
        for (std::size_t i = 0; i < 10u; ++i) {
            check(journal.append(entries[i]).has_value(), "file append succeeds");
        }
        const auto records = journal.read_all();
        check(records.has_value() && records.value().size() == 10u, "file journal reads back");

        // One writer at a time.
        check(error_of(FileJournal::open(path)) == Error::OPEN_FAILED,
              "second writer on an open journal is refused");
    }
    // Reopen continues the chain.
    {
        auto opened = FileJournal::open(path);
        check(opened.has_value(), "existing file journal reopens");
        if (!opened.has_value()) {
            return;
        }
        FileJournal& journal = opened.value();
        check(journal.head().record_count == 10u, "reopened head has 10 records");
        for (std::size_t i = 10; i < entries.size(); ++i) {
            check(journal.append(entries[i]).has_value(), "append after reopen succeeds");
        }
        check(journal.head() == reference.head(), "file head equals memory head");
        const auto records = journal.read_all();
        const auto expected = reference.read_all();
        check(records.has_value() && expected.has_value() && records.value() == expected.value(),
              "file replay equals memory replay across a reopen");
    }
    check(read_file(path) == reference.bytes(), "file bytes equal memory bytes (bit-for-bit)");

    // Bad paths fail closed.
    check(error_of(FileJournal::open(dir / "missing" / "x.journal")) == Error::OPEN_FAILED,
          "path in a missing directory is OPEN_FAILED");
    check(error_of(FileJournal::open(dir)) == Error::OPEN_FAILED, "a directory is OPEN_FAILED");
    check(error_of(FileJournal::open(std::filesystem::path{})) == Error::OPEN_FAILED,
          "empty path is OPEN_FAILED");
    check(error_of(FileJournal::open(std::filesystem::path{"NUL"})) == Error::OPEN_FAILED,
          "a device (NUL) is OPEN_FAILED");

    // A read-only file cannot be opened for appending.
    {
        const auto ro = dir / "readonly.journal";
        write_file(ro, build(make_entries(1, 1)).bytes);
        std::error_code ec;
        std::filesystem::permissions(ro,
                                     std::filesystem::perms::owner_write |
                                         std::filesystem::perms::group_write |
                                         std::filesystem::perms::others_write,
                                     std::filesystem::perm_options::remove, ec);
        check(!ec, "test file made read-only");
        check(error_of(FileJournal::open(ro)) == Error::OPEN_FAILED,
              "read-only file is OPEN_FAILED");
        std::filesystem::permissions(ro, std::filesystem::perms::owner_write,
                                     std::filesystem::perm_options::add, ec);
    }

    // Injected write error: nothing written, halted, earlier records intact.
    {
        const auto p = dir / "write_error.journal";
        auto opened = FileJournal::open(p, FaultPlan{FileFault::WRITE_ERROR, 3});
        check(opened.has_value(), "write-error journal opens");
        if (opened.has_value()) {
            FileJournal& journal = opened.value();
            check(journal.append(entries[0]).has_value() && journal.append(entries[1]).has_value(),
                  "appends before the fault succeed");
            const auto failed = journal.append(entries[2]);
            check(error_of(failed) == Error::WRITE_FAILED, "injected write error is WRITE_FAILED");
            check(journal.halted(), "file journal halts on a write error");
            check(error_of(journal.append(entries[3])) == Error::JOURNAL_HALTED,
                  "append after a write error is refused");
            if (!failed.has_value()) {
                check_halts(d::GlobalTradingState::PAPER, failed.failure(),
                            "file write error in PAPER");
            }
        }
    }
    {
        auto reopened = FileJournal::open(dir / "write_error.journal");
        check(reopened.has_value() && reopened.value().head().record_count == 2u,
              "after a write error the file holds the two confirmed records");
    }

    // Injected partial write: the torn record is detected and never repaired.
    const auto torn = dir / "torn.journal";
    {
        auto opened = FileJournal::open(torn, FaultPlan{FileFault::PARTIAL_WRITE, 2});
        check(opened.has_value(), "partial-write journal opens");
        if (opened.has_value()) {
            FileJournal& journal = opened.value();
            check(journal.append(entries[1]).has_value(), "append before the torn write succeeds");
            const auto failed = journal.append(entries[2]);
            check(error_of(failed) == Error::WRITE_FAILED,
                  "injected partial write is WRITE_FAILED");
            check(journal.halted(), "file journal halts on a partial write");
            check(error_of(journal.read_all()) == Error::TRUNCATED_RECORD,
                  "torn record is TRUNCATED_RECORD on read");
        }
    }
    {
        const auto size_before = std::filesystem::file_size(torn);
        const auto reopened = FileJournal::open(torn);
        check(error_of(reopened) == Error::TRUNCATED_RECORD,
              "journal with a torn record does not reopen (fail closed)");
        check(std::filesystem::file_size(torn) == size_before, "torn journal is not truncated");
    }

    // Injected sync failure.
    {
        auto opened = FileJournal::open(dir / "sync.journal", FaultPlan{FileFault::SYNC_ERROR, 1});
        check(opened.has_value(), "sync-failure journal opens");
        if (opened.has_value()) {
            FileJournal& journal = opened.value();
            const auto failed = journal.append(entries[1]);
            check(error_of(failed) == Error::SYNC_FAILED, "injected sync failure is SYNC_FAILED");
            check(journal.halted() && journal.head() == a::JournalHead::genesis(),
                  "sync failure halts; head not advanced");
            check(error_of(journal.append(entries[2])) == Error::JOURNAL_HALTED,
                  "append after a sync failure is refused");
        }
    }

    // Tampering with the file on disk is detected when it is opened.
    {
        const auto p = dir / "tampered.journal";
        const Built b = build(make_entries(1, 3));
        Bytes tampered = b.bytes;
        tampered[b.offsets[1] + 37] =
            static_cast<std::uint8_t>(tampered[b.offsets[1] + 37] ^ 0x01u);
        write_file(p, tampered);
        check(error_of(FileJournal::open(p)) == Error::CORRUPTED_CHAIN,
              "file with a changed payload byte is CORRUPTED_CHAIN");
        write_file(p, concat({b.record_bytes(0), b.record_bytes(2)}));
        check(error_of(FileJournal::open(p)) == Error::SEQUENCE_GAP,
              "file with a removed record is SEQUENCE_GAP");
        write_file(p, b.bytes);
        check(FileJournal::open(p).has_value(), "restored file opens");
    }
}

// ---------------------------------------------------------------------------
// No I/O or ambient time in audit_api
// ---------------------------------------------------------------------------

constexpr std::array<std::string_view, 33> banned_tokens{
    // Ambient time (as in clock_test).
    "system_clock",
    "steady_clock",
    "high_resolution_clock",
    "utc_clock",
    "tai_clock",
    "gps_clock",
    "file_clock",
    "<chrono>",
    "<ctime>",
    "<time.h>",
    "std::time(",
    "timespec_get",
    "gettimeofday",
    "clock_gettime",
    "GetSystemTime",
    "GetTickCount",
    "QueryPerformanceCounter",
    // I/O and environment.
    "<windows.h>",
    "<fstream>",
    "<iostream>",
    "<cstdio>",
    "<stdio.h>",
    "<filesystem>",
    "<io.h>",
    "<unistd.h>",
    "fopen",
    "CreateFile",
    "WriteFile",
    "ReadFile",
    "getenv",
    "printf",
    "std::cout",
    "bcrypt",
};

std::vector<std::string> banned_tokens_in(const std::filesystem::path& file)
{
    std::vector<std::string> found;
    std::ifstream in(file, std::ios::binary);
    if (!in) {
        check(false, "open " + file.string());
        return found;
    }
    std::ostringstream buffer;
    buffer << in.rdbuf();
    const std::string text = buffer.str();
    for (const std::string_view token : banned_tokens) {
        if (text.find(token) != std::string::npos) {
            found.emplace_back(token);
        }
    }
    return found;
}

// ---------------------------------------------------------------------------
// Monotonic record time (TPLAT-067)
// ---------------------------------------------------------------------------

a::JournalEntry timed_entry(std::int64_t offset_ns, d::AuditEventType type, std::uint64_t producer)
{
    return a::JournalEntry{d::Timestamp{base_time + offset_ns}, d::ProducerId{producer}, type,
                           Bytes{0x5A, static_cast<std::uint8_t>(offset_ns & 0xFF)}};
}

d::Timestamp t_at(std::int64_t offset_ns) { return d::Timestamp{base_time + offset_ns}; }

// The time order report of a journal's records, or nullopt.
std::optional<a::TimeOrderReport> order_of(const a::JournalReader& journal)
{
    const auto records = journal.read_all();
    if (!records.has_value()) {
        return std::nullopt;
    }
    const auto order = a::check_time_order(records.value());
    return order.has_value() ? std::optional{order.value()} : std::nullopt;
}

void test_clock_regression_codec()
{
    using AT = d::AuditEventType;
    const a::ClockRegressionRecord rec{t_at(5), t_at(9), AT::ALERT};
    const auto payload = a::encode_clock_regression(rec);
    check(payload.has_value() && payload.value().size() == a::clock_regression_payload_bytes &&
              payload.value()[0] == a::clock_regression_format_version &&
              payload.value()[17] == static_cast<std::uint8_t>(AT::ALERT),
          "regression codec: 18-byte payload, version first, entry type last");
    if (!payload.has_value()) {
        return;
    }
    const auto back = a::decode_clock_regression(payload.value());
    check(back.has_value() && back.value() == rec, "regression codec: round trip");

    check(error_of(a::encode_clock_regression({t_at(9), t_at(9), AT::ALERT})) ==
              Error::INVALID_ENTRY,
          "regression codec: equal times are refused");
    check(error_of(a::encode_clock_regression({t_at(10), t_at(9), AT::ALERT})) ==
              Error::INVALID_ENTRY,
          "regression codec: a later observed time is refused");
    check(error_of(a::encode_clock_regression({t_at(5), t_at(9), AT::CLOCK_REGRESSION})) ==
              Error::INVALID_ENTRY,
          "regression codec: evidence cannot name itself");
    check(error_of(a::encode_clock_regression({t_at(5), t_at(9), static_cast<AT>(19)})) ==
              Error::INVALID_ENTRY,
          "regression codec: an undefined entry type is refused");

    const Bytes good = payload.value();
    const auto decode_error = [](const Bytes& b) {
        return error_of(a::decode_clock_regression(b));
    };
    for (std::size_t n = 0; n < good.size(); ++n) {
        check(decode_error(Bytes(good.begin(), good.begin() + static_cast<std::ptrdiff_t>(n))) ==
                  Error::MALFORMED_RECORD,
              "regression codec: a short payload is malformed");
    }
    Bytes longer = good;
    longer.push_back(0);
    check(decode_error(longer) == Error::MALFORMED_RECORD,
          "regression codec: an overlong payload is malformed");
    Bytes version = good;
    version[0] = 2;
    check(decode_error(version) == Error::MALFORMED_RECORD,
          "regression codec: another version is malformed");
    for (const std::uint8_t type : {std::uint8_t{18}, std::uint8_t{19}, std::uint8_t{255}}) {
        Bytes bad = good;
        bad[17] = type;
        check(decode_error(bad) == Error::MALFORMED_RECORD,
              "regression codec: entry type CLOCK_REGRESSION or undefined is malformed");
    }
    Bytes swapped = good;
    std::swap_ranges(swapped.begin() + 1, swapped.begin() + 9, swapped.begin() + 9);
    check(decode_error(swapped) == Error::MALFORMED_RECORD,
          "regression codec: observed after recorded_at is malformed");
    Bytes equal = good;
    std::copy(equal.begin() + 9, equal.begin() + 17, equal.begin() + 1);
    check(decode_error(equal) == Error::MALFORMED_RECORD,
          "regression codec: observed equal to recorded_at is malformed");
}

void test_time_ordered_entries()
{
    using AT = d::AuditEventType;
    const a::JournalEntry entry = timed_entry(100, AT::ALERT, 7);
    const auto alone = [&](std::optional<d::Timestamp> previous) {
        const auto out = a::time_ordered_entries(previous, entry);
        return out.has_value() && out.value().size() == 1u && out.value()[0] == entry;
    };
    check(alone(std::nullopt), "time order: the first entry is stored as given");
    check(alone(t_at(99)), "time order: a later entry is stored as given");
    check(alone(t_at(100)), "time order: an entry at the previous time is stored as given");

    const auto out = a::time_ordered_entries(t_at(101), entry);
    check(out.has_value() && out.value().size() == 2u, "time order: an earlier entry gives two");
    if (out.has_value() && out.value().size() == 2u) {
        const a::JournalEntry& evidence = out.value()[0];
        const a::JournalEntry& stored = out.value()[1];
        const auto rec = a::decode_clock_regression(evidence.payload);
        check(evidence.type == AT::CLOCK_REGRESSION && evidence.timestamp == t_at(101) &&
                  evidence.producer == entry.producer && rec.has_value() &&
                  rec.value() == a::ClockRegressionRecord{t_at(100), t_at(101), AT::ALERT},
              "time order: evidence at the previous time names the observed time and type");
        check(stored.timestamp == t_at(101) && stored.producer == entry.producer &&
                  stored.type == entry.type && stored.payload == entry.payload,
              "time order: the entry is clamped to the previous time, otherwise unchanged");
    }

    auto bad_producer = entry;
    bad_producer.producer = d::ProducerId{0};
    check(error_of(a::time_ordered_entries(t_at(101), bad_producer)) == Error::INVALID_ENTRY,
          "time order: producer zero is refused before any evidence");
    auto own = entry;
    own.type = AT::CLOCK_REGRESSION;
    check(error_of(a::time_ordered_entries(std::nullopt, own)) == Error::INVALID_ENTRY,
          "time order: a caller cannot append CLOCK_REGRESSION");
    auto undefined = entry;
    undefined.type = static_cast<AT>(19);
    check(error_of(a::time_ordered_entries(t_at(101), undefined)) == Error::INVALID_ENTRY,
          "time order: an undefined type is refused");
    auto big = entry;
    big.payload.assign(a::max_payload_bytes + 1u, 0x11);
    check(error_of(a::time_ordered_entries(t_at(101), big)) == Error::INVALID_ENTRY,
          "time order: an oversized payload is refused before any evidence");
}

void test_memory_journal_monotonic()
{
    using AT = d::AuditEventType;
    a::MemoryJournal journal;
    check(journal.append(timed_entry(100, AT::ALERT, 7)).has_value(), "monotonic: first append");
    const auto back = journal.append(timed_entry(40, AT::OPERATOR_ACTION, 8));
    check(back.has_value() && back.value().sequence.value() == 3u &&
              back.value().timestamp == t_at(100) && back.value().type == AT::OPERATOR_ACTION,
          "monotonic: a backward append returns the entry's record, clamped, after evidence");
    check(journal.head().record_count == 3u, "monotonic: evidence and entry both stored");
    // Still behind: evidence again; equal and later: none.
    check(journal.append(timed_entry(60, AT::ALERT, 7)).has_value() &&
              journal.head().record_count == 5u,
          "monotonic: a second backward append is evidenced again");
    check(journal.append(timed_entry(100, AT::ALERT, 7)).has_value() &&
              journal.head().record_count == 6u,
          "monotonic: an append at the last time needs no evidence");
    check(journal.append(timed_entry(150, AT::ALERT, 7)).has_value() &&
              journal.head().record_count == 7u,
          "monotonic: a later append needs no evidence");
    const auto records = journal.read_all();
    check(records.has_value(), "monotonic: the journal verifies");
    const auto order = order_of(journal);
    check(order && *order == a::TimeOrderReport{2, 0, 0},
          "monotonic: two evidence records, no backward step");
    if (records.has_value() && records.value().size() == 7u) {
        const auto& r = records.value();
        const auto ev = a::decode_clock_regression(r[1].payload);
        check(r[1].type == AT::CLOCK_REGRESSION && r[1].producer == d::ProducerId{8} &&
                  ev.has_value() && ev.value().observed == t_at(40) &&
                  ev.value().recorded_at == t_at(100) &&
                  ev.value().entry_type == AT::OPERATOR_ACTION,
              "monotonic: the evidence keeps the caller's reading and producer");
        bool ordered = true;
        for (std::size_t i = 1; i < r.size(); ++i) {
            ordered = ordered && !(r[i].timestamp < r[i - 1u].timestamp);
        }
        check(ordered && r.back().timestamp == t_at(150), "monotonic: times never decrease");
    }

    // A caller's own CLOCK_REGRESSION entry halts the writer, like any
    // invalid entry.
    a::MemoryJournal forged;
    check(error_of(forged.append(timed_entry(1, AT::CLOCK_REGRESSION, 7))) ==
                  Error::INVALID_ENTRY &&
              forged.halted() && forged.head() == a::JournalHead::genesis(),
          "monotonic: a forged CLOCK_REGRESSION entry is refused and halts");

    // A fault on a backward append hits the evidence: nothing is confirmed.
    for (const a::MemoryFault fault : {a::MemoryFault::WRITE_FAILED, a::MemoryFault::PARTIAL_WRITE,
                                       a::MemoryFault::SYNC_FAILED}) {
        a::MemoryJournal faulty;
        check(faulty.append(timed_entry(100, AT::ALERT, 7)).has_value(), "fault: first append");
        const a::JournalHead before = faulty.head();
        faulty.fail_next_append(fault);
        const auto failed = faulty.append(timed_entry(50, AT::ALERT, 7));
        check(!failed.has_value() && failed.failure().record_number == 2u && faulty.halted() &&
                  faulty.head() == before,
              "fault: a backward append fails at the evidence record and halts");
        check(error_of(faulty.append(timed_entry(200, AT::ALERT, 7))) == Error::JOURNAL_HALTED,
              "fault: later appends are refused");
    }
}

// Evidence that is malformed or does not match the next record is refused.
void test_check_time_order_failures()
{
    using AT = d::AuditEventType;
    const auto evidence = [](std::int64_t observed, std::int64_t at, AT names,
                             std::uint64_t producer) {
        const auto payload =
            a::encode_clock_regression(a::ClockRegressionRecord{t_at(observed), t_at(at), names});
        return a::JournalEntry{t_at(at), d::ProducerId{producer}, AT::CLOCK_REGRESSION,
                               payload.has_value() ? payload.value() : Bytes{}};
    };
    const auto order_error =
        [](const std::vector<a::JournalEntry>& entries) -> std::optional<a::JournalFailure> {
        Bytes bytes;
        a::JournalHead head = a::JournalHead::genesis();
        for (const auto& e : entries) {
            const auto encoded = a::encode_next_record(head, e);
            if (!encoded.has_value()) {
                return encoded.failure();
            }
            bytes.insert(bytes.end(), encoded.value().bytes.begin(), encoded.value().bytes.end());
            head = encoded.value().head_after;
        }
        const auto records = a::verify_journal(bytes, head);
        if (!records.has_value()) {
            return records.failure();
        }
        const auto order = a::check_time_order(records.value());
        if (order.has_value()) {
            return std::nullopt;
        }
        return order.failure();
    };
    const std::optional<a::JournalFailure> at2{a::JournalFailure{Error::MALFORMED_RECORD, 2, 0}};
    const auto first = timed_entry(100, AT::ALERT, 7);
    const auto clamped = timed_entry(100, AT::ALERT, 7);

    check(!order_error({first, evidence(50, 100, AT::ALERT, 7), clamped}),
          "order check: matching evidence is accepted");
    check(order_error({first, evidence(50, 100, AT::ALERT, 7)}) == at2,
          "order check: evidence with no record after it");
    check(order_error({first, evidence(50, 100, AT::ALERT, 7), timed_entry(100, AT::ALERT, 8)}) ==
              at2,
          "order check: the next record from another producer");
    check(order_error({first, evidence(50, 100, AT::OPERATOR_ACTION, 7), clamped}) == at2,
          "order check: the next record of another type");
    check(order_error({first, evidence(50, 100, AT::ALERT, 7), timed_entry(101, AT::ALERT, 7)}) ==
              at2,
          "order check: the next record at another time");
    auto shifted = evidence(50, 100, AT::ALERT, 7);
    shifted.timestamp = t_at(101);
    check(order_error({first, shifted, timed_entry(101, AT::ALERT, 7)}) == at2,
          "order check: evidence whose own time is not recorded_at");
    auto garbled = evidence(50, 100, AT::ALERT, 7);
    garbled.payload[0] = 9;
    check(order_error({first, garbled, clamped}) == at2,
          "order check: a malformed evidence payload");
}

void test_file_journal_monotonic(const std::filesystem::path& dir)
{
    using AT = d::AuditEventType;
    const auto path = dir / "monotonic.journal";
    a::MemoryJournal reference;
    {
        auto opened = ad::FileJournal::open(path);
        check(opened.has_value(), "file monotonic: opens");
        if (!opened.has_value()) {
            return;
        }
        for (const std::int64_t t : {std::int64_t{100}, std::int64_t{30}}) {
            check(opened.value().append(timed_entry(t, AT::ALERT, 7)).has_value() &&
                      reference.append(timed_entry(t, AT::ALERT, 7)).has_value(),
                  "file monotonic: append");
        }
    }
    {
        // Reopened, the last record's time (100) is recovered from the file.
        auto opened = ad::FileJournal::open(path);
        check(opened.has_value() && opened.value().head().record_count == 3u,
              "file monotonic: reopens after evidence");
        if (!opened.has_value()) {
            return;
        }
        check(opened.value().append(timed_entry(20, AT::ALERT, 7)).has_value() &&
                  reference.append(timed_entry(20, AT::ALERT, 7)).has_value() &&
                  opened.value().head().record_count == 5u,
              "file monotonic: a backward append after a reopen is evidenced");
        check(opened.value().head() == reference.head() && read_file(path) == reference.bytes(),
              "file monotonic: file bytes equal memory bytes");
        const auto order = order_of(opened.value());
        check(order && *order == a::TimeOrderReport{2, 0, 0},
              "file monotonic: two evidence records, no backward step");
    }
    // A planned fault on a backward append hits the evidence record.
    for (const ad::FileFault fault :
         {ad::FileFault::WRITE_ERROR, ad::FileFault::PARTIAL_WRITE, ad::FileFault::SYNC_ERROR}) {
        const auto faulty_path = dir / "monotonic-fault.journal";
        std::error_code ec;
        std::filesystem::remove(faulty_path, ec);
        auto opened = ad::FileJournal::open(faulty_path, ad::FaultPlan{fault, 2});
        check(opened.has_value(), "file fault: opens");
        if (!opened.has_value()) {
            continue;
        }
        check(opened.value().append(timed_entry(100, AT::ALERT, 7)).has_value(),
              "file fault: first append");
        const auto failed = opened.value().append(timed_entry(50, AT::ALERT, 7));
        check(!failed.has_value() && failed.failure().record_number == 2u &&
                  opened.value().halted() && opened.value().head().record_count == 1u,
              "file fault: a backward append fails at the evidence record and halts");
    }
}

// A journal written before TPLAT-067 (times going backward) still verifies,
// reports its backward step, and a writer continues it monotonically.
void test_pre_tplat067_journal(const std::filesystem::path& dir)
{
    using AT = d::AuditEventType;
    Bytes bytes;
    a::JournalHead head = a::JournalHead::genesis();
    for (const std::int64_t t : {std::int64_t{100}, std::int64_t{40}, std::int64_t{70}}) {
        const auto encoded = a::encode_next_record(head, timed_entry(t, AT::ALERT, 7));
        check(encoded.has_value(), "legacy: raw encode");
        if (!encoded.has_value()) {
            return;
        }
        bytes.insert(bytes.end(), encoded.value().bytes.begin(), encoded.value().bytes.end());
        head = encoded.value().head_after;
    }
    const auto records = a::verify_journal(bytes, head);
    check(records.has_value() && records.value().size() == 3u,
          "legacy: a backward journal still verifies");
    if (!records.has_value()) {
        return;
    }
    const auto order = a::check_time_order(records.value());
    check(order.has_value() && order.value() == a::TimeOrderReport{0, 1, 2},
          "legacy: one backward step, at record 2, no evidence");

    const auto path = dir / "legacy.journal";
    {
        std::ofstream out(path, std::ios::binary);
        out.write(reinterpret_cast<const char*>(bytes.data()),
                  static_cast<std::streamsize>(bytes.size()));
    }
    auto opened = ad::FileJournal::open(path);
    check(opened.has_value(), "legacy: the file journal opens");
    if (!opened.has_value()) {
        return;
    }
    // The last record is at 70: an entry at 60 is evidenced, one at 80 is not.
    check(opened.value().append(timed_entry(60, AT::ALERT, 7)).has_value() &&
              opened.value().head().record_count == 5u,
          "legacy: a writer continues after the last record's time, with evidence");
    check(opened.value().append(timed_entry(80, AT::ALERT, 7)).has_value() &&
              opened.value().head().record_count == 6u,
          "legacy: a later entry needs no evidence");
    const auto continued = order_of(opened.value());
    check(continued && *continued == a::TimeOrderReport{1, 1, 2},
          "legacy: only the old backward step remains");
}

void test_no_io_in_audit_api(const std::filesystem::path& root)
{
    int scanned = 0;
    for (const auto& dir :
         {root / "include" / "trading_platform" / "audit", root / "src" / "audit_api"}) {
        std::error_code ec;
        check(std::filesystem::is_directory(dir, ec),
              "audit_api directory exists: " + dir.string());
        for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end;
             it.increment(ec)) {
            const auto ext = it->path().extension();
            if (!it->is_regular_file() || (ext != ".hpp" && ext != ".cpp")) {
                continue;
            }
            ++scanned;
            for (const std::string& token : banned_tokens_in(it->path())) {
                check(false, "banned token '" + token + "' in " + it->path().string());
            }
        }
        check(!ec, "audit_api directory scanned without error");
    }
    check(scanned >= 5, "all audit_api headers and sources scanned");

    // Positive control: the scan does detect the file adapter's I/O.
    const auto adapter_hits =
        banned_tokens_in(root / "src" / "adapter_file_journal" / "file_journal.cpp");
    check(!adapter_hits.empty(), "scan detects file I/O in the adapter (positive control)");
}

}  // namespace

int main(int argc, char** argv)
{
    if (argc != 3) {
        std::fprintf(stderr, "usage: audit_journal_test <repository root> <scratch directory>\n");
        return 2;
    }
    const std::filesystem::path root{argv[1]};
    const std::filesystem::path scratch = std::filesystem::path{argv[2]} / "audit_journal_test.tmp";

    std::error_code ec;
    std::filesystem::remove_all(scratch, ec);
    check(!ec, "scratch directory cleared");
    std::filesystem::create_directories(scratch, ec);
    check(!ec, "scratch directory created");

    test_sha256_vectors();
    test_record_encoding();
    test_memory_journal_replay();
    test_tamper_detection();
    test_sequence_and_truncation();
    test_memory_write_failures();
    test_clock_regression_codec();
    test_time_ordered_entries();
    test_memory_journal_monotonic();
    test_check_time_order_failures();
    if (!ec) {
        test_file_journal(scratch);
        test_file_journal_monotonic(scratch);
        test_pre_tplat067_journal(scratch);
    }
    test_no_io_in_audit_api(root);

    std::filesystem::remove_all(scratch, ec);

#ifdef NDEBUG
    const bool ndebug_defined = true;
#else
    const bool ndebug_defined = false;
#endif
    std::printf("audit_journal_test: %d checks, %d failures (NDEBUG %s)\n", g_checks, g_failures,
                ndebug_defined ? "defined" : "not defined");
    return g_failures == 0 ? 0 : 1;
}
