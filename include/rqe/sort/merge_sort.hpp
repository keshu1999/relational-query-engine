#ifndef RQE_SORT_MERGE_SORT_HPP
#define RQE_SORT_MERGE_SORT_HPP

#include "rqe/data/row.hpp"
#include "rqe/sort/row_comparator.hpp"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace rqe {

using BudgetedRows = std::vector<Row, BudgetAllocator<Row>>;

// One byte per row giving a row's key offset, the first key position where it differs from the row before it.
using KeyOffsets = std::vector<std::uint8_t, BudgetAllocator<std::uint8_t>>;

// Preserves input order among rows whose sort keys compare equal.
// Validates all rows against the comparator's schema before sorting, including singleton input and empty sort keys.
// Schema validation throws invalid_argument without changing input rows or execution statistics.
void stable_merge_sort(BudgetedRows& rows, const RowComparator& comparator);
void stable_merge_sort(std::vector<Row>& rows, const RowComparator& comparator);

// Sorts only the first count rows, leaving the rest in place and unvalidated.
void stable_merge_sort(BudgetedRows& rows, std::size_t count, const RowComparator& comparator);

// Also sets offsets to one key offset per sorted row, 0 for the first, found during the sort at no extra comparisons.
// The merges keep both heads coded against the last row written, so offset-value codes settle many comparisons without key columns.
void stable_merge_sort(BudgetedRows& rows, std::size_t count, const RowComparator& comparator, KeyOffsets& offsets);
void stable_merge_sort(std::vector<Row>& rows, const RowComparator& comparator, std::vector<std::uint8_t>& offsets);

// With cache_rows, rows not already in order sort as stretches of cache_rows rows, sized to stay in the processor cache, merged all at once.
// Ties go to the earlier stretch, so the sort stays stable, and it returns how many stretches it merged, or 0 when it sorted the rows whole.
// The merge's bookkeeping is charged to the rows' allocator before any row moves, and when it does not fit the rows sort whole.
std::size_t stable_merge_sort(BudgetedRows& rows, std::size_t count, const RowComparator& comparator, std::size_t cache_rows);
std::size_t stable_merge_sort(BudgetedRows& rows, std::size_t count, const RowComparator& comparator, KeyOffsets& offsets,
                              std::size_t cache_rows);
std::size_t stable_merge_sort(std::vector<Row>& rows, const RowComparator& comparator, std::size_t cache_rows);
std::size_t stable_merge_sort(std::vector<Row>& rows, const RowComparator& comparator, std::vector<std::uint8_t>& offsets,
                              std::size_t cache_rows);

}

#endif
