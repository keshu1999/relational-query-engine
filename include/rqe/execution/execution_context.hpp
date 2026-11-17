#ifndef RQE_EXECUTION_EXECUTION_CONTEXT_HPP
#define RQE_EXECUTION_EXECUTION_CONTEXT_HPP

#include "rqe/config/execution_defaults.hpp"
#include "rqe/execution/execution_stats.hpp"
#include "rqe/execution/memory_budget.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>

namespace rqe {

struct ExecutionOptions {
    std::size_t memory_budget_bytes = config::default_memory_budget_bytes;
    std::filesystem::path temporary_directory = std::filesystem::temp_directory_path();
    std::uint64_t random_seed = 42;
    bool tracing_enabled = false;
    // Whether sorts carry offset-value codes, which settle many comparisons without reading key columns.
    bool offset_value_coding = true;
    // Bytes of rows an in-memory sort orders as one cache-sized run before merging the runs at once, or 0 to sort each batch whole.
    std::size_t cache_bytes = config::default_cache_bytes;
};

class ExecutionContext {
public:
    explicit ExecutionContext(ExecutionOptions options = {});

    ExecutionContext(const ExecutionContext&) = delete;
    ExecutionContext& operator = (const ExecutionContext&) = delete;
    ExecutionContext(ExecutionContext&&) = delete;
    ExecutionContext& operator = (ExecutionContext&&) = delete;

    [[nodiscard]] const ExecutionOptions& options() const noexcept;
    [[nodiscard]] MemoryBudget& memory() noexcept;
    [[nodiscard]] const MemoryBudget& memory() const noexcept;
    [[nodiscard]] ExecutionStats& stats() noexcept;
    [[nodiscard]] const ExecutionStats& stats() const noexcept;

private:
    ExecutionOptions options_;
    MemoryBudget memory_;
    ExecutionStats stats_{};
};

}

#endif
