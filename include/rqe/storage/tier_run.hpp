#ifndef RQE_STORAGE_TIER_RUN_HPP
#define RQE_STORAGE_TIER_RUN_HPP

#include "rqe/storage/disk_quota.hpp"
#include "rqe/storage/run_file.hpp"

namespace rqe {

class StorageTier;
struct TierRunState;

// A completed v2 run and its charge on one tier of an execution.
// Its execution context must outlive every writer, run and reader.
class TierRun {
public:
    TierRun(TierRun&&) noexcept = default;
    TierRun& operator=(TierRun&& other);
    friend void swap(TierRun& left, TierRun& right) noexcept { left.state_.swap(right.state_); }
    [[nodiscard]] const RunFileInfo& info() const;
    [[nodiscard]] const StorageTier& tier() const;
    [[nodiscard]] const std::filesystem::path& path() const;
    // The reader pins the file and its charge until the last reader handle is released.
    [[nodiscard]] std::shared_ptr<RunReader> open_reader(const Schema& schema, std::size_t buffer_bytes) const;
    [[nodiscard]] static std::uint64_t merge_size(const Schema& schema, std::span<const TierRun> inputs);
    void remove();

private:
    friend class TierRunWriter;
    explicit TierRun(std::shared_ptr<TierRunState> state) noexcept;
    [[nodiscard]] const TierRunState& state() const;
    std::shared_ptr<TierRunState> state_;
};

class TierRunWriter {
public:
    void append(const Row& row, std::size_t offset = static_cast<std::size_t>(-1));
    [[nodiscard]] TierRun finish();

private:
    friend class StorageTier;
    TierRunWriter(std::shared_ptr<TierRunState> state, const Schema& schema, std::uint64_t ceiling, std::size_t buffer);
    std::shared_ptr<TierRunState> state_;
    RunFileSize size_;
    std::uint64_t ceiling_;
    MemoryReservation bookkeeping_;
    RunWriter writer_;
};

class StorageTier {
public:
    [[nodiscard]] const std::filesystem::path& root() const noexcept { return root_; }
    [[nodiscard]] const DiskQuota& quota() const noexcept { return quota_; }
    [[nodiscard]] const TierTransfers& transfers() const noexcept { return transfers_; }
    [[nodiscard]] const ModeledDevice* device() const noexcept { return device_.get(); }
    [[nodiscard]] std::size_t page_bytes() const noexcept { return page_bytes_; }
    // Bounds used by Sort for a live file, an open writer, and the additional pin for an open reader.
    [[nodiscard]] static std::size_t retained_bytes(const Schema& schema, std::size_t path_length) noexcept;
    [[nodiscard]] static std::size_t writer_bytes(const Schema& schema, std::size_t path_length) noexcept;
    [[nodiscard]] static std::size_t reader_pin_bytes() noexcept;
    // A null result means this tier cannot reserve the requested bytes.
    [[nodiscard]] std::unique_ptr<TierRunWriter> try_write(const Schema& schema, std::uint64_t ceiling,
                                                           std::size_t buffer_bytes);

private:
    friend class StorageTiers;
    friend class TierRun;
    friend class TierRunWriter;
    friend struct TierRunReader;
    StorageTier(ExecutionContext& context, const TierOptions& options, bool unlimited);
    std::filesystem::path root_;
    std::size_t page_bytes_;
    DiskQuota quota_;
    TierTransfers transfers_;
    std::unique_ptr<ModeledDevice> device_;
    RunIO io_;
};

class StorageTiers {
public:
    [[nodiscard]] StorageTier& ssd() noexcept { return ssd_; }
    [[nodiscard]] StorageTier& hdd() noexcept { return hdd_; }

private:
    friend class ExecutionContext;
    StorageTiers(ExecutionContext& context, const StorageTierOptions& options);
    void resolve_roots();
    void check_cleanup();
    StorageTier ssd_;
    StorageTier hdd_;
    bool ssd_enabled_;
    bool resolved_ = false;
};

}

#endif
