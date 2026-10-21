#ifndef RQE_SORT_ROW_COMPARATOR_HPP
#define RQE_SORT_ROW_COMPARATOR_HPP

#include "rqe/data/row.hpp"
#include "rqe/data/schema.hpp"
#include "rqe/execution/execution_stats.hpp"
#include "rqe/sort/sort_key.hpp"

namespace rqe {

class RowComparator {
public:
    RowComparator(
        Schema schema,
        SortKey key,
        ExecutionStats& stats);

    // Checks the full row against the owned schema, including non-key columns.
    // Throws invalid_argument on mismatch without changing statistics.
    void validate_row(const Row& row) const;

    [[nodiscard]] int compare(const Row& left, const Row& right) const;

    [[nodiscard]] bool operator()(const Row& left, const Row& right) const;

private:
    Schema schema_;
    SortKey key_;
    ExecutionStats& stats_;
};

}

#endif
