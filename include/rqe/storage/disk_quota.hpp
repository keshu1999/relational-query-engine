#ifndef RQE_STORAGE_DISK_QUOTA_HPP
#define RQE_STORAGE_DISK_QUOTA_HPP

#include "rqe/execution/budget_allocator.hpp"
#include "rqe/storage/temp_run_file.hpp"

#include <cstdint>
#include <list>
#include <optional>
#include <utility>

namespace rqe {

// Logical bytes of one temporary-file tier, managed by the execution thread.
// The quota and its RAM budget must outlive its reservations.
class DiskQuota {
    struct Entry {
        std::uint64_t bytes;
        MemoryReservation path_charge;
        std::optional<TempRunFile> file;
        bool finished = false;
        bool abandoned = false;
    };
    using Entries = std::list<Entry, BudgetAllocator<Entry>>;

public:
    class Reservation {
    public:
        Reservation(const Reservation&) = delete;
        Reservation& operator=(const Reservation&) = delete;
        Reservation(Reservation&& other) noexcept;
        // If removing the old destination fails, both handles retain their original files.
        Reservation& operator=(Reservation&& other);
        ~Reservation();
        // Exchange a finished output with a descriptor while the displaced file still has a charged owner.
        friend void swap(Reservation& a, Reservation& b) noexcept {
            using std::swap;
            swap(a.quota_, b.quota_);
            swap(a.entry_, b.entry_);
        }

        // The reservation must cover all writes.
        // Close the writer before finish() or remove().
        const TempRunFile& create_file(const std::filesystem::path& directory);
        // Read the closed file's length, return unused bytes and transfer the charge to live files.
        void finish(std::optional<std::uint64_t> expected_bytes = std::nullopt);
        // Cancels an unused reservation or deletes its file.
        // Failure preserves the charge and path for retry.
        void remove();

    private:
        friend class DiskQuota;
        Reservation(DiskQuota& quota, Entries::iterator entry) noexcept;
        DiskQuota* quota_;
        Entries::iterator entry_;
    };

    // nullopt is unlimited within the uint64_t counter range.
    // A finite zero accepts only empty reservations.
    DiskQuota(std::optional<std::uint64_t> limit, MemoryBudget& memory);
    DiskQuota(const DiskQuota&) = delete;
    DiskQuota& operator=(const DiskQuota&) = delete;

    // A refused disk reservation leaves all counters unchanged.
    // Each ledger node is charged to memory.
    [[nodiscard]] std::optional<Reservation> try_reserve(std::uint64_t bytes);
    [[nodiscard]] std::uint64_t available_bytes() const noexcept;
    [[nodiscard]] std::uint64_t reserved_bytes() const noexcept { return reserved_; }
    [[nodiscard]] std::uint64_t live_bytes() const noexcept { return live_; }
    [[nodiscard]] std::uint64_t peak_bytes() const noexcept { return peak_; }

    // A list node holds two links and the allocation header beside the entry.
    [[nodiscard]] static constexpr std::size_t entry_memory_bound() noexcept {
        return sizeof(Entry) + 2 * sizeof(void*) + allocation_slack_bytes;
    }

    // Retry failed destructor cleanups before tearing down the execution.
    // A still-present file keeps its charge and its filesystem_error reports the path.
    void retry_cleanup();
    [[nodiscard]] bool empty() const noexcept { return entries_.empty(); }

private:
    void remove(Entries::iterator entry);
    std::optional<std::uint64_t> limit_;
    MemoryBudget& memory_;
    Entries entries_;
    std::uint64_t reserved_ = 0;
    std::uint64_t live_ = 0;
    std::uint64_t peak_ = 0;
};

}

#endif
