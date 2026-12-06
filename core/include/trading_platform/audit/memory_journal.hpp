#pragma once

// In-memory journal: the deterministic fake of the journal ports (TPLAT-014;
// component-boundaries.md section 4). It keeps the exact bytes a file journal
// would write, so tests and replay can compare them, and it can be told to
// fail its next append to exercise the halting rule. Record times never go
// backward (TPLAT-067; audit/journal.hpp). No I/O, no clock reads.
// Not thread-safe.

#include <trading_platform/audit/journal.hpp>

#include <cstdint>
#include <optional>
#include <vector>

namespace trading_platform::audit {

// Storage faults the fake can simulate on its next append.
enum class MemoryFault : std::uint8_t {
    WRITE_FAILED = 0,   // Nothing is stored.
    PARTIAL_WRITE = 1,  // The first half of the record is stored (torn write).
    SYNC_FAILED = 2,    // The whole record is stored but not confirmed durable.
};

class MemoryJournal final : public JournalWriter, public JournalReader {
  public:
    MemoryJournal() = default;

    [[nodiscard]] JournalResult<JournalRecord> append(const JournalEntry& entry) noexcept override;
    [[nodiscard]] bool halted() const noexcept override { return halted_; }
    [[nodiscard]] JournalHead head() const noexcept override { return head_; }
    // Verifies the stored bytes; the result must contain head().
    [[nodiscard]] JournalResult<std::vector<JournalRecord>> read_all() const noexcept override;

    // The next append fails with `fault` (used once). When the append stores
    // two records (a CLOCK_REGRESSION record first), the fault hits the first.
    void fail_next_append(MemoryFault fault) noexcept { pending_fault_ = fault; }

    const std::vector<std::uint8_t>& bytes() const noexcept { return bytes_; }

  private:
    [[nodiscard]] JournalResult<JournalRecord> append_one(const JournalEntry& entry) noexcept;

    std::vector<std::uint8_t> bytes_;
    JournalHead head_ = JournalHead::genesis();
    std::optional<domain::Timestamp> last_time_;  // Time of the last stored record.
    bool halted_ = false;
    std::optional<MemoryFault> pending_fault_;
};

}  // namespace trading_platform::audit
