#ifndef RQE_SORT_SORT_METRICS_HPP
#define RQE_SORT_SORT_METRICS_HPP

#include <cstddef>
#include <cstdint>
#include <vector>

namespace rqe {

// Rows and encoded payload bytes of one persisted sorted run.
struct RunMetrics {
    std::uint64_t rows = 0;
    std::uint64_t bytes = 0;
};

// One intermediate merge step: how many runs it consumed and the run it produced.
struct MergeMetrics {
    std::size_t fan_in = 0;
    RunMetrics produced;
};

// Measurements of one Sort pass, registered when open() succeeds.
// output_rows and collapsed_rows grow while the consumer streams and are final only after exhaustion.
// Initial runs are the spilled parts of batches and of rows held after open().
// in_memory_rows counts the rows that were never written.
// With in-sort grouping, collapsed_rows counts rows absorbed into an earlier tied row, so input_rows equals output_rows plus collapsed_rows at exhaustion.
struct SortMetrics {
    // The lists keep only their first entries, while the totals below stay exact.
    static constexpr std::size_t listed_entries_limit = 1024;

    std::uint64_t input_rows = 0;
    std::uint64_t output_rows = 0;
    std::uint64_t in_memory_rows = 0;
    std::uint64_t collapsed_rows = 0;
    std::vector<RunMetrics> initial_runs;
    std::vector<MergeMetrics> intermediate_merges;
    std::uint64_t initial_run_count = 0;
    std::uint64_t initial_run_rows = 0;
    std::uint64_t initial_run_bytes = 0;
    std::uint64_t intermediate_merge_count = 0;
    // Inputs of the final merge, counting the rows still in memory as one and a chain of runs already in key order as one.
    std::size_t final_fan_in = 0;
    // Runs the final merge read straight after another run of the same chain instead of merging them.
    std::size_t chained_runs = 0;
    std::size_t merge_buffer_bytes = 0;
    // Cache-sized runs that in-memory sorts formed and merged at once, across every batch.
    std::uint64_t cache_runs = 0;
    // The most spare buffers any merge read ahead into, or 0 when every merge read each block only when it needed it.
    std::size_t read_ahead_buffers = 0;
    // Blocks the inputs of read-ahead merges read when they needed them, and blocks that forecasting had already read.
    std::uint64_t demand_blocks = 0;
    std::uint64_t prefetched_blocks = 0;
    // Prefetched blocks still being read when needed and the seconds spent waiting, which vary from run to run.
    std::uint64_t prefetch_waits = 0;
    double prefetch_wait_seconds = 0;
    // Key comparisons that chose which input to read ahead for, which row comparisons leave out.
    std::uint64_t forecast_comparisons = 0;

    void record_initial_run(const RunMetrics& run);

    void record_intermediate_merge(const MergeMetrics& merge);
};

// log2(N!), the comparison lower bound for sorting N distinct keys, which is 0 for N <= 1.
// Computed with lgamma, so it is a close floating-point approximation, not an exact count.
[[nodiscard]] double log2_factorial(std::uint64_t n);

}

#endif
