#ifndef RQE_SORT_MERGE_SORT_HPP
#define RQE_SORT_MERGE_SORT_HPP

#include "rqe/data/row.hpp"
#include "rqe/sort/row_comparator.hpp"

#include <cstddef>
#include <vector>

namespace rqe {

using BudgetedRows = std::vector<Row, BudgetAllocator<Row>>;

// Preserves input order among rows whose sort keys compare equal.
// Validates all rows against the comparator's schema before sorting, including singleton input and empty sort keys.
// Schema validation throws invalid_argument without changing input rows or execution statistics.
void stable_merge_sort(BudgetedRows& rows, const RowComparator& comparator);
void stable_merge_sort(std::vector<Row>& rows, const RowComparator& comparator);

// Sorts only the first count rows, leaving the rest in place and unvalidated.
void stable_merge_sort(BudgetedRows& rows, std::size_t count, const RowComparator& comparator);

}

#endif
