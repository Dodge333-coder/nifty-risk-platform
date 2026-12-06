// In-memory journal fake (TPLAT-014). See
// include/trading_platform/audit/memory_journal.hpp.

#include <trading_platform/audit/memory_journal.hpp>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace trading_platform::audit {

JournalResult<JournalRecord> MemoryJournal::append(const JournalEntry& entry) noexcept
{
    const auto next = domain::SequenceNumber{head_.record_count}.next();
    const std::uint64_t number = next ? next->value() : 0u;
    if (halted_) {
        return JournalFailure{JournalError::JOURNAL_HALTED, number, 0};
    }
    auto planned = time_ordered_entries(last_time_, entry);
    if (!planned.has_value()) {
        halted_ = true;
        return JournalFailure{planned.failure().error, number, 0};
    }
    std::optional<JournalResult<JournalRecord>> stored;
    for (const JournalEntry& one : planned.value()) {
        stored.emplace(append_one(one));
        if (!stored->has_value()) {
            break;
        }
    }
    return std::move(*stored);
}

JournalResult<JournalRecord> MemoryJournal::append_one(const JournalEntry& entry) noexcept
{
    const auto next = domain::SequenceNumber{head_.record_count}.next();
    const std::uint64_t number = next ? next->value() : 0u;
    try {
        auto encoded = encode_next_record(head_, entry);
        if (!encoded.has_value()) {
            halted_ = true;
            return encoded.failure();
        }
        EncodedRecord record = std::move(encoded).value();

        const std::optional<MemoryFault> fault = pending_fault_;
        pending_fault_.reset();
        if (fault) {
            halted_ = true;
            switch (*fault) {
            case MemoryFault::WRITE_FAILED:
                return JournalFailure{JournalError::WRITE_FAILED, number, 0};
            case MemoryFault::PARTIAL_WRITE:
                bytes_.insert(bytes_.end(), record.bytes.begin(),
                              record.bytes.begin() +
                                  static_cast<std::ptrdiff_t>(record.bytes.size() / 2u));
                return JournalFailure{JournalError::WRITE_FAILED, number, 0};
            case MemoryFault::SYNC_FAILED:
                bytes_.insert(bytes_.end(), record.bytes.begin(), record.bytes.end());
                return JournalFailure{JournalError::SYNC_FAILED, number, 0};
            }
            return JournalFailure{JournalError::WRITE_FAILED, number, 0};
        }

        bytes_.insert(bytes_.end(), record.bytes.begin(), record.bytes.end());
        head_ = record.head_after;
        last_time_ = record.record.timestamp;
        return std::move(record.record);
    } catch (...) {
        halted_ = true;
        return JournalFailure{JournalError::RESOURCE_EXHAUSTED, number, 0};
    }
}

JournalResult<std::vector<JournalRecord>> MemoryJournal::read_all() const noexcept
{
    return verify_journal(std::span<const std::uint8_t>{bytes_}, head_);
}

}  // namespace trading_platform::audit
