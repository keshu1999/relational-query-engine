#ifndef RQE_EXECUTION_EXECUTION_STATS_HPP
#define RQE_EXECUTION_EXECUTION_STATS_HPP

#include "rqe/sort/sort_metrics.hpp"

#include <cstdint>
#include <vector>

namespace rqe {

struct ExecutionStats {
    std::uint64_t rows_scanned = 0;

    std::uint64_t row_comparisons = 0;
    std::uint64_t key_column_comparisons = 0;

    std::uint64_t bytes_read = 0;
    std::uint64_t bytes_written = 0;

    // One entry per successful Sort open(), in completion order.
    std::vector<SortMetrics> sort_metrics;
};

}

#endif
