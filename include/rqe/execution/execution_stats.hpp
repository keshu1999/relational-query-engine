#ifndef RQE_EXECUTION_EXECUTION_STATS_HPP
#define RQE_EXECUTION_EXECUTION_STATS_HPP

#include "rqe/sort/sort_metrics.hpp"

#include <cstdint>
#include <vector>

namespace rqe {

// What one hash join did, recorded when it opens and updated until its last pass ends.
struct HashJoinMetrics {
    // Rows of the left input it probed with and of the right input it built its first table from.
    std::uint64_t probe_rows = 0;
    std::uint64_t build_rows = 0;
    // Partitions of the first pass, and partitions of any pass whose rows moved to run files.
    std::uint64_t partitions = 0;
    std::uint64_t spilled_partitions = 0;
    // Rows written to partition files, counting each time a pass writes a row again.
    std::uint64_t spilled_rows = 0;
    // Later passes over spilled partitions, the deepest of them, where the first pass is 0, and those that built on the left input.
    std::uint64_t partition_passes = 0;
    std::uint64_t deepest_pass = 0;
    std::uint64_t reversed_passes = 0;
    // Spilled partitions whose rows on one side all share one key, joined chunk by chunk instead of partitioned again.
    std::uint64_t single_key_partitions = 0;
};

struct ExecutionStats {
    std::uint64_t rows_scanned = 0;

    std::uint64_t row_comparisons = 0;
    std::uint64_t key_column_comparisons = 0;

    std::uint64_t bytes_read = 0;
    std::uint64_t bytes_written = 0;

    // One entry per successful Sort open(), in completion order.
    std::vector<SortMetrics> sort_metrics;

    // Row comparisons that offset-value codes settled without reading any key column, a subset of row_comparisons.
    // It and every later field come after the original ones, so positional initializers of those keep their meaning.
    std::uint64_t offset_decided_comparisons = 0;

    // One entry per successful HashJoin open(), in open order.
    std::vector<HashJoinMetrics> hash_join_metrics{};
};

}

#endif
