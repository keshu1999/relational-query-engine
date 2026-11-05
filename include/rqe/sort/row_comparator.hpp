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
    // Owns schema and key, but borrows stats.
    // The statistics object must outlive this comparator and all copies.
    // Copies update the same statistics object.
    RowComparator(
        Schema schema,
        SortKey key,
        ExecutionStats& stats);

    // Checks the full row against the owned schema, including non-key columns.
    // Throws invalid_argument on mismatch without changing statistics.
    void validate_row(const Row& row) const;

    // Returns -1, 0, or 1 for left-before-right, tied keys, or left-after-right.
    // Ties concern only sort keys, not whole-row equality or SQL equality.
    // Checks row widths and visited key columns only, so use validate_row() for full schema validation before sorting.
    // Updates the borrowed statistics even though this method is const.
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
