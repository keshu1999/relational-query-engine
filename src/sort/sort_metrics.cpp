#include "rqe/sort/sort_metrics.hpp"

#include <cmath>

namespace rqe {

void SortMetrics::record_initial_run(const RunMetrics& run) {
    initial_run_count++;
    initial_run_rows += run.rows;
    initial_run_bytes += run.bytes;
    if (initial_runs.size() < listed_entries_limit) {
        initial_runs.push_back(run);
    }
}

void SortMetrics::record_intermediate_merge(const MergeMetrics& merge) {
    intermediate_merge_count++;
    if (intermediate_merges.size() < listed_entries_limit) {
        intermediate_merges.push_back(merge);
    }
}

double log2_factorial(std::uint64_t n) {
    if (n <= 1) {
        return 0.0;
    }
    return std::lgamma(static_cast<double>(n) + 1.0) / std::log(2.0);
}

}
