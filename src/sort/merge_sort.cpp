#include "rqe/sort/merge_sort.hpp"

#include <cstddef>
#include <stdexcept>
#include <utility>
#include <vector>

namespace rqe {

namespace {

// Merges [begin, middle) and [middle, end).
template <typename RowVector>
void merge_ranges(
    RowVector& rows,
    RowVector& scratch,
    std::size_t begin,
    std::size_t middle,
    std::size_t end,
    const RowComparator& comparator
) {
    std::size_t left = begin;
    std::size_t right = middle;
    std::size_t output = begin;

    while (left < middle && right < end) {
        if (comparator.compare(rows[left], rows[right]) <= 0) {
            scratch[output] = std::move(rows[left]);
            left++;
        } else {
            scratch[output] = std::move(rows[right]);
            right++;
        }
        output++;
    }

    while (left < middle) {
        scratch[output] = std::move(rows[left]);
        left++;
        output++;
    }

    while (right < end) {
        scratch[output] = std::move(rows[right]);
        right++;
        output++;
    }

    for (std::size_t index = begin; index < end; index++) {
        rows[index] = std::move(scratch[index]);
    }
}

template <typename RowVector>
void sort_range(
    RowVector& rows,
    RowVector& scratch,
    std::size_t begin,
    std::size_t end,
    const RowComparator& comparator
) {
    if (end - begin < 2) {
        return;
    }

    const std::size_t middle = begin + (end - begin) / 2;

    sort_range(rows, scratch, begin, middle, comparator);
    sort_range(rows, scratch, middle, end, comparator);

    merge_ranges(rows, scratch, begin, middle, end, comparator);
}

template <typename RowVector>
void stable_merge_sort_impl(RowVector& rows, std::size_t count, const RowComparator& comparator) {
    // Validate before any row moves, because a late comparison failure could discard rows already moved into scratch.
    for (std::size_t i = 0; i < count; i++) {
        comparator.validate_row(rows[i]);
    }

    if (count < 2) {
        return;
    }

    RowVector scratch(count, rows.get_allocator());

    sort_range(rows, scratch, 0, count, comparator);
}

}

void stable_merge_sort(std::vector<Row>& rows, const RowComparator& comparator) {
    stable_merge_sort_impl(rows, rows.size(), comparator);
}

void stable_merge_sort(BudgetedRows& rows, const RowComparator& comparator) {
    stable_merge_sort_impl(rows, rows.size(), comparator);
}

void stable_merge_sort(BudgetedRows& rows, std::size_t count, const RowComparator& comparator) {
    if (count > rows.size()) {
        throw std::invalid_argument("Sort prefix is longer than the rows");
    }
    stable_merge_sort_impl(rows, count, comparator);
}

}
