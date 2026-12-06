// Append-only file journal adapter (TPLAT-014). See
// include/trading_platform/adapters/file_journal.hpp.

#include <trading_platform/adapters/file_journal.hpp>

#ifndef _WIN32
#error "adapter_file_journal: only the Win32 file backend is implemented (TPLAT-014)"
#endif

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include <windows.h>

namespace trading_platform::adapters {

namespace {

// Largest chunk passed to one ReadFile/WriteFile call.
constexpr std::size_t max_io_chunk = std::size_t{1} << 30;

// Reads a whole file through a separate read-only handle. The writer's handle
// allows readers; this handle allows the writer.
std::optional<std::vector<std::uint8_t>> read_file(const std::filesystem::path& path)
{
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return std::nullopt;
    }
    std::optional<std::vector<std::uint8_t>> result;
    LARGE_INTEGER size{};
    if (GetFileSizeEx(h, &size) != 0 && size.QuadPart >= 0 &&
        static_cast<std::uint64_t>(size.QuadPart) <=
            static_cast<std::uint64_t>(std::numeric_limits<std::ptrdiff_t>::max())) {
        std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size.QuadPart));
        std::size_t done = 0;
        bool ok = true;
        while (ok && done < bytes.size()) {
            const DWORD want = static_cast<DWORD>(std::min(bytes.size() - done, max_io_chunk));
            DWORD got = 0;
            ok = ReadFile(h, bytes.data() + done, want, &got, nullptr) != 0 && got != 0;
            done += got;
        }
        if (ok) {
            result = std::move(bytes);
        }
    }
    CloseHandle(h);
    return result;
}

}  // namespace

// Owns the append-only Win32 handle.
class FileJournal::Handle {
  public:
    explicit Handle(HANDLE h) noexcept : h_{h} {}
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    ~Handle() { CloseHandle(h_); }

    // Writes every byte at the end of the file; false on any error or short
    // write. The handle has append access only, so it cannot overwrite.
    bool write(std::span<const std::uint8_t> bytes) noexcept
    {
        std::size_t done = 0;
        while (done < bytes.size()) {
            const DWORD want = static_cast<DWORD>(std::min(bytes.size() - done, max_io_chunk));
            DWORD wrote = 0;
            if (WriteFile(h_, bytes.data() + done, want, &wrote, nullptr) == 0 || wrote != want) {
                return false;
            }
            done += wrote;
        }
        return true;
    }

    // Flushes the file to the storage device.
    bool sync() noexcept { return FlushFileBuffers(h_) != 0; }

  private:
    HANDLE h_;
};

FileJournal::FileJournal(std::filesystem::path path, std::unique_ptr<Handle> handle,
                         audit::JournalHead head, std::optional<domain::Timestamp> last_time,
                         std::optional<FaultPlan> faults) noexcept
    : path_{std::move(path)}, handle_{std::move(handle)}, head_{head}, last_time_{last_time},
      faults_{faults}
{
}

FileJournal::FileJournal(FileJournal&&) noexcept = default;
FileJournal& FileJournal::operator=(FileJournal&&) noexcept = default;
FileJournal::~FileJournal() = default;

audit::JournalResult<FileJournal> FileJournal::open(const std::filesystem::path& path,
                                                    std::optional<FaultPlan> faults) noexcept
{
    using audit::JournalError;
    using audit::JournalFailure;
    try {
        if (path.empty()) {
            return JournalFailure{JournalError::OPEN_FAILED, 0, 0};
        }
        // FILE_APPEND_DATA without FILE_WRITE_DATA: every write goes to the end
        // of the file. Sharing allows readers only, so there is one writer.
        HANDLE h =
            CreateFileW(path.c_str(), FILE_APPEND_DATA | FILE_READ_ATTRIBUTES, FILE_SHARE_READ,
                        nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            return JournalFailure{JournalError::OPEN_FAILED, 0, 0};
        }
        auto handle = std::make_unique<Handle>(h);
        if (GetFileType(h) != FILE_TYPE_DISK) {
            return JournalFailure{JournalError::OPEN_FAILED, 0, 0};
        }

        const auto bytes = read_file(path);
        if (!bytes) {
            return JournalFailure{JournalError::READ_FAILED, 0, 0};
        }
        auto records = audit::verify_journal(std::span<const std::uint8_t>{*bytes});
        if (!records.has_value()) {
            return records.failure();
        }
        const std::vector<audit::JournalRecord>& existing = records.value();
        const std::optional<domain::Timestamp> last_time =
            existing.empty() ? std::nullopt : std::optional{existing.back().timestamp};
        return FileJournal{path, std::move(handle), audit::head_of(existing), last_time, faults};
    } catch (...) {
        return JournalFailure{JournalError::RESOURCE_EXHAUSTED, 0, 0};
    }
}

audit::JournalResult<audit::JournalRecord>
FileJournal::append(const audit::JournalEntry& entry) noexcept
{
    using audit::JournalError;
    using audit::JournalFailure;
    const auto next = domain::SequenceNumber{head_.record_count}.next();
    const std::uint64_t number = next ? next->value() : 0u;
    if (halted_) {
        return JournalFailure{JournalError::JOURNAL_HALTED, number, 0};
    }
    auto planned = audit::time_ordered_entries(last_time_, entry);
    if (!planned.has_value()) {
        halted_ = true;
        return JournalFailure{planned.failure().error, number, 0};
    }
    ++appends_;
    std::optional<FileFault> fault =
        faults_ && faults_->on_append == appends_ ? std::optional{faults_->fault} : std::nullopt;
    std::optional<audit::JournalResult<audit::JournalRecord>> stored;
    for (const audit::JournalEntry& one : planned.value()) {
        stored.emplace(append_one(one, fault));
        fault.reset();  // Only the first record of this append.
        if (!stored->has_value()) {
            break;
        }
    }
    return std::move(*stored);
}

audit::JournalResult<audit::JournalRecord>
FileJournal::append_one(const audit::JournalEntry& entry, std::optional<FileFault> fault) noexcept
{
    using audit::JournalError;
    using audit::JournalFailure;
    const auto next = domain::SequenceNumber{head_.record_count}.next();
    const std::uint64_t number = next ? next->value() : 0u;
    try {
        auto encoded = audit::encode_next_record(head_, entry);
        if (!encoded.has_value()) {
            halted_ = true;
            return encoded.failure();
        }
        audit::EncodedRecord record = std::move(encoded).value();
        const std::span<const std::uint8_t> bytes{record.bytes};

        if (fault == FileFault::WRITE_ERROR) {
            halted_ = true;
            return JournalFailure{JournalError::WRITE_FAILED, number, 0};
        }
        if (fault == FileFault::PARTIAL_WRITE) {
            halted_ = true;
            // The simulated failure is reported whatever this write returns.
            static_cast<void>(handle_->write(bytes.first(bytes.size() / 2u)));
            return JournalFailure{JournalError::WRITE_FAILED, number, 0};
        }
        if (!handle_->write(bytes)) {
            halted_ = true;
            return JournalFailure{JournalError::WRITE_FAILED, number, 0};
        }
        if (fault == FileFault::SYNC_ERROR || !handle_->sync()) {
            halted_ = true;
            return JournalFailure{JournalError::SYNC_FAILED, number, 0};
        }
        head_ = record.head_after;
        last_time_ = record.record.timestamp;
        return std::move(record.record);
    } catch (...) {
        halted_ = true;
        return JournalFailure{JournalError::RESOURCE_EXHAUSTED, number, 0};
    }
}

audit::JournalResult<std::vector<audit::JournalRecord>> FileJournal::read_all() const noexcept
{
    try {
        const auto bytes = read_file(path_);
        if (!bytes) {
            return audit::JournalFailure{audit::JournalError::READ_FAILED, 0, 0};
        }
        return audit::verify_journal(std::span<const std::uint8_t>{*bytes}, head_);
    } catch (...) {
        return audit::JournalFailure{audit::JournalError::RESOURCE_EXHAUSTED, 0, 0};
    }
}

}  // namespace trading_platform::adapters
