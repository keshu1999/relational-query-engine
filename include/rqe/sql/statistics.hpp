#ifndef RQE_SQL_STATISTICS_HPP
#define RQE_SQL_STATISTICS_HPP

#include "rqe/execution/execution_context.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

namespace rqe::sql {

// What every plan of one statement measured, from subqueries run while planning to the rows shown.
struct StatementStats {
    ExecutionStats execution;
    std::size_t peak_bytes = 0;
    // How many plans ran, which is 0 for a statement such as USE that reads no table.
    std::size_t plans = 0;

    // Adds a finished context's counters and keeps the largest peak, since a statement's plans run one after another.
    void add(const ExecutionContext& context);
    // Keeps the largest peak without allocating, for work that ends after a change is already made.
    void note_peak(std::size_t bytes) noexcept;
};

// What the shell shows after a statement while .stats is on.
struct StatsReport {
    StatementStats stats;
    std::size_t budget_bytes = 0;
    std::optional<std::uint64_t> rows_returned;
    double milliseconds = 0;
};

// Formats a report as aligned lines, in ANSI colors when color is set.
[[nodiscard]] std::string format_stats(const StatsReport& report, bool color);

}

#endif
