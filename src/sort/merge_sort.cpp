#include "rqe/sort/merge_sort.hpp"

#include <cstddef>
#include <utility>
#include <vector>

namespace rqe {

namespace {

// Merges [begin, middle) and [middle, end).
void merge_ranges(
    std::vector<Row>& rows,
    std::vector<Row>& scratch,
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
            ++left;
        } else {
            scratch[output] = std::move(rows[right]);
            ++right;
        }
        ++output;
    }

    while (left < middle) {
        scratch[output] = std::move(rows[left]);
        ++left;
        ++output;
    }

    while (right < end) {
        scratch[output] = std::move(rows[right]);
        ++right;
        ++output;
    }

    for (std::size_t index = begin; index < end; ++index) {
        rows[index] = std::move(scratch[index]);
    }
}

void sort_range(
    std::vector<Row>& rows,
    std::vector<Row>& scratch,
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

}

void stable_merge_sort(std::vector<Row>& rows, const RowComparator& comparator) {
    // Validate before any row moves
    // Late comparison failure could discard rows already moved into scratch.
    for (const auto& row : rows) {
        comparator.validate_row(row);
    }

    if (rows.size() < 2) {
        return;
    }

    std::vector<Row> scratch(rows.size());

    sort_range(rows, scratch, 0, rows.size(), comparator);
}

}
