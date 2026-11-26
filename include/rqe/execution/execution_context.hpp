#ifndef RQE_EXECUTION_EXECUTION_CONTEXT_HPP
#define RQE_EXECUTION_EXECUTION_CONTEXT_HPP

#include "rqe/config/execution_defaults.hpp"
#include "rqe/execution/execution_stats.hpp"
#include "rqe/execution/memory_budget.hpp"
#include "rqe/storage/modeled_device.hpp"
#include "rqe/storage/run_io.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>

namespace rqe {

class StorageTiers;

struct ExecutionOptions {
    std::size_t memory_budget_bytes = config::default_memory_budget_bytes;
    std::filesystem::path temporary_directory = std::filesystem::temp_directory_path();
    std::uint64_t random_seed = 42;
    bool tracing_enabled = false;
    // Whether sorts carry offset-value codes, which settle many comparisons without reading key columns.
    bool offset_value_coding = true;
    // Bytes of rows an in-memory sort orders as one cache-sized run before merging the runs at once, or 0 to sort each batch whole.
    std::size_t cache_bytes = config::default_cache_bytes;
    // Whether merges forecast which run file input empties its buffer first and read that input's next block on a background thread.
    bool read_ahead = true;
    // Run file transfers also take as long as a device with this latency and bandwidth would take, one transfer at a time.
    // Both at 0, the default, leave transfers at the speed of the real file system, and any other values must suit ModeledDevice.
    double device_latency_seconds = 0;
    double device_bandwidth_bytes_per_second = 0;
    // Largest I/O buffer of a sort's run files and a merge join's spilled key groups, one storage page.
    // A page below an operator's smallest buffer leaves that smallest buffer.
    std::size_t page_bytes = config::default_page_bytes;
    std::optional<StorageTierOptions> storage_tiers = std::nullopt;
};

class ExecutionContext {
public:
    explicit ExecutionContext(ExecutionOptions options = {});

    // Charges memory to shared, such as another context's budget, while keeping its own statistics and device.
    // The options' memory budget is replaced by the shared budget's limit.
    ExecutionContext(ExecutionOptions options, MemoryBudget& shared);

    ~ExecutionContext();
    ExecutionContext(const ExecutionContext&) = delete;
    ExecutionContext& operator = (const ExecutionContext&) = delete;
    ExecutionContext(ExecutionContext&&) = delete;
    ExecutionContext& operator = (ExecutionContext&&) = delete;

    [[nodiscard]] const ExecutionOptions& options() const noexcept;
    [[nodiscard]] MemoryBudget& memory() noexcept;
    [[nodiscard]] const MemoryBudget& memory() const noexcept;
    [[nodiscard]] ExecutionStats& stats() noexcept;
    [[nodiscard]] const ExecutionStats& stats() const noexcept;
    // The device that run file transfers wait for, or nullptr when the options model none.
    [[nodiscard]] ModeledDevice* device() const noexcept;

    [[nodiscard]] const RunIO& run_io() const noexcept { return run_io_; }
    // Resolves the configured directories on first use.
    [[nodiscard]] StorageTiers& storage_tiers();
    // Call after releasing this execution's run handles and readers to report outstanding files and cleanup failures.
    void check_storage_cleanup();
    // The execution owner closes all participating roots inside work, including on early exit.
    // Check both ledgers after that scope unwinds and preserve any execution failure.
    void run_with_checked_storage(const std::function<void()>& work);

private:
    ExecutionOptions options_;
    MemoryBudget memory_;
    ExecutionStats stats_{};
    std::unique_ptr<ModeledDevice> device_;
    RunIO run_io_{*this, device_.get(), nullptr};
    std::unique_ptr<StorageTiers> tiers_;
};

}

#endif
