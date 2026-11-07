#ifndef RQE_SORT_ROW_COMPARATOR_HPP
#define RQE_SORT_ROW_COMPARATOR_HPP

#include "rqe/data/row.hpp"
#include "rqe/data/schema.hpp"
#include "rqe/execution/execution_stats.hpp"
#include "rqe/sort/sort_key.hpp"

namespace rqe {

// Orders two non-NULL values of one type exactly as an ascending sort key does, without counting a comparison.
// Returns -1, 0, or 1, and throws invalid_argument for NULL or mismatched values.
[[nodiscard]] int compare_values(const Value& left, const Value& right);

class RowComparator {
public:
    // Owns schema and key and borrows stats, which must outlive the comparator and every copy.
    RowComparator(
        Schema schema,
        SortKey key,
        ExecutionStats& stats);

    // Checks the full row against the owned schema, including non-key columns.
    // Throws invalid_argument on mismatch without changing statistics.
    void validate_row(const Row& row) const;

    // Returns -1, 0, or 1 on sort keys only (not whole-row or SQL equality), updating the borrowed statistics.
    // Checks only row widths and visited key columns, while validate_row() does full validation.
    [[nodiscard]] int compare(const Row& left, const Row& right) const;

    // Equivalent to compare(left, right) < 0, including its statistics updates.
    [[nodiscard]] bool operator()(const Row& left, const Row& right) const;

private:
    Schema schema_;
    SortKey key_;
    ExecutionStats& stats_;
};

}

#endif
