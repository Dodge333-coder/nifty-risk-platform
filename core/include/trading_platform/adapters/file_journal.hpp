#pragma once

// Append-only file storage for the audit journal (TPLAT-014).
//
// FileJournal implements the audit_api journal ports on one local file in the
// record format of audit/journal.hpp. It is an adapter (adapter_file_journal):
// only orchestration and tests may depend on it
// (scripts/check_dependency_direction.py), and the domain never sees a file.
//
// - open() creates the file if it is absent, reads and verifies every
//   existing record, and continues the chain after the last one. A file that
//   does not verify (corrupted, torn, or out of sequence) is not opened: the
//   journal fails closed and a human must investigate. It is never repaired
//   or truncated automatically.
// - The file is opened for appending only, and no other writer may open it
//   while this one holds it. Readers may.
// - append() writes the whole record and flushes it to the storage device
//   before returning it. Any failure halts the journal (audit/journal.hpp).
// - Record times never go backward (TPLAT-067): open() takes the last
//   record's time, and an entry with a lower time is stored after a
//   CLOCK_REGRESSION record, both at that time (audit/journal.hpp).
//
// A FaultPlan simulates one storage failure for fault-injection tests
// (build-and-reproducibility.md section 6.3). It can only make an append
// fail; it never makes a failed write look successful.
//
// Implemented for Windows (Win32 file API) only; other platforms fail to
// build. Not thread-safe.

#include <trading_platform/audit/journal.hpp>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <vector>

namespace trading_platform::adapters {

enum class FileFault : std::uint8_t {
    WRITE_ERROR = 0,    // Nothing is written; the write fails (error or disk full).
    PARTIAL_WRITE = 1,  // The first half of the record is written, then the write fails.
    SYNC_ERROR = 2,     // The record is written; flushing it to the device fails.
};

// The fault fires on the on_append-th append (1-based) after open(). When
// that append stores two records (a CLOCK_REGRESSION record first), the fault
// hits the first.
struct FaultPlan {
    FileFault fault;
    std::uint64_t on_append;
};

class FileJournal final : public audit::JournalWriter, public audit::JournalReader {
  public:
    [[nodiscard]] static audit::JournalResult<FileJournal>
    open(const std::filesystem::path& path,
         std::optional<FaultPlan> faults = std::nullopt) noexcept;

    FileJournal(FileJournal&&) noexcept;
    FileJournal& operator=(FileJournal&&) noexcept;
    FileJournal(const FileJournal&) = delete;
    FileJournal& operator=(const FileJournal&) = delete;
    ~FileJournal() override;

    [[nodiscard]] audit::JournalResult<audit::JournalRecord>
    append(const audit::JournalEntry& entry) noexcept override;
    [[nodiscard]] bool halted() const noexcept override { return halted_; }
    [[nodiscard]] audit::JournalHead head() const noexcept override { return head_; }
    // Reads the file again and verifies it; the result must contain head().
    [[nodiscard]] audit::JournalResult<std::vector<audit::JournalRecord>>
    read_all() const noexcept override;

    const std::filesystem::path& path() const noexcept { return path_; }

  private:
    class Handle;

    FileJournal(std::filesystem::path path, std::unique_ptr<Handle> handle, audit::JournalHead head,
                std::optional<domain::Timestamp> last_time,
                std::optional<FaultPlan> faults) noexcept;

    [[nodiscard]] audit::JournalResult<audit::JournalRecord>
    append_one(const audit::JournalEntry& entry, std::optional<FileFault> fault) noexcept;

    std::filesystem::path path_;
    std::unique_ptr<Handle> handle_;
    audit::JournalHead head_;
    std::optional<domain::Timestamp> last_time_;  // Time of the last stored record.
    bool halted_ = false;
    std::optional<FaultPlan> faults_;
    std::uint64_t appends_ = 0;
};

}  // namespace trading_platform::adapters
