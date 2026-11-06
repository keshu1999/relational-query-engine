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
// Initial runs are the spilled batches; a purely in-memory sort has none and reports in_memory_rows instead.
// With in-sort grouping, collapsed_rows counts rows absorbed into an earlier tied row, so input_rows equals output_rows plus collapsed_rows at exhaustion.
struct SortMetrics {
    // The per-run and per-merge lists keep only their first entries, so reporting stays bounded however many runs a sort writes.
    static constexpr std::size_t listed_entries_limit = 1024;

    std::uint64_t input_rows = 0;
    std::uint64_t output_rows = 0;
    std::uint64_t in_memory_rows = 0;
    std::uint64_t collapsed_rows = 0;
    std::vector<RunMetrics> initial_runs;
    std::vector<MergeMetrics> intermediate_merges;
    // Exact totals over every initial run and intermediate merge, including those beyond the listed entries.
    std::uint64_t initial_run_count = 0;
    std::uint64_t initial_run_rows = 0;
    std::uint64_t initial_run_bytes = 0;
    std::uint64_t intermediate_merge_count = 0;
    std::size_t final_fan_in = 0;
    std::size_t merge_buffer_bytes = 0;

    // Counts one initial run in the totals and lists it while the list has room.
    void record_initial_run(const RunMetrics& run);

    // Counts one intermediate merge and lists it while the list has room.
    void record_intermediate_merge(const MergeMetrics& merge);
};

// log2(N!), the comparison lower bound for sorting N distinct keys; 0 for N <= 1.
// Computed with lgamma, so it is a close floating-point approximation, not an exact count.
[[nodiscard]] double log2_factorial(std::uint64_t n);

}

#endif
