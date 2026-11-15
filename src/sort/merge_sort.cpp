#include "rqe/sort/merge_sort.hpp"

#include <algorithm>
#include <array>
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

// A batch with at most this many ordered stretches merges them pairwise, so sorted input costs one comparison per row.
constexpr std::size_t max_natural_runs = 64;

using RunEnds = std::array<std::size_t, max_natural_runs>;

template <typename RowVector>
void reverse_range(RowVector& rows, std::size_t begin, std::size_t end) {
    std::reverse(rows.begin() + static_cast<std::ptrdiff_t>(begin), rows.begin() + static_cast<std::ptrdiff_t>(end));
}

// Finds the maximal ordered stretches from the front and returns how many there are, or zero once there are more than limit.
// Leading ties join whichever direction follows them, and each pair of neighbors is compared once.
// A falling stretch reverses each group of equal keys as the scan leaves it, then reverses whole, so ties keep their input order.
template <typename RowVector>
std::size_t find_natural_runs(RowVector& rows, std::size_t count, const RowComparator& comparator, RunEnds& ends,
                              std::size_t limit) {
    std::size_t runs = 0;
    std::size_t begin = 0;
    while (begin < count) {
        if (runs == limit) {
            return 0;
        }
        std::size_t end = begin + 1;
        int order = 0;
        while (end < count && (order = comparator.compare(rows[end - 1], rows[end])) == 0) {
            end++;
        }
        if (order < 0) {
            for (end++; end < count && comparator.compare(rows[end - 1], rows[end]) <= 0; end++) {
            }
        } else if (order > 0) {
            std::size_t group = begin;
            while (order > 0) {
                reverse_range(rows, group, end);
                group = end++;
                order = 0;
                while (end < count && (order = comparator.compare(rows[end - 1], rows[end])) == 0) {
                    end++;
                }
            }
            reverse_range(rows, group, end);
            reverse_range(rows, begin, end);
        }
        ends[runs++] = end;
        begin = end;
    }
    return runs;
}

// Merges two adjacent sorted stretches, first checking whether they are already in order or entirely in reverse order.
// Moving the right stretch in front is stable only when its every key is strictly smaller, so equal keys never swap.
template <typename RowVector>
void merge_adjacent(RowVector& rows, RowVector& scratch, std::size_t begin, std::size_t middle, std::size_t end,
                    const RowComparator& comparator) {
    if (comparator.compare(rows[middle - 1], rows[middle]) <= 0) {
        return;
    }
    if (comparator.compare(rows[end - 1], rows[begin]) < 0) {
        std::rotate(rows.begin() + static_cast<std::ptrdiff_t>(begin), rows.begin() + static_cast<std::ptrdiff_t>(middle),
                    rows.begin() + static_cast<std::ptrdiff_t>(end));
        return;
    }
    merge_ranges(rows, scratch, begin, middle, end, comparator);
}

// Merges neighboring stretches in rounds, always left before right, until one remains.
template <typename RowVector>
void merge_natural_runs(RowVector& rows, RowVector& scratch, RunEnds& ends, std::size_t runs,
                        const RowComparator& comparator) {
    while (runs > 1) {
        std::size_t merged = 0;
        std::size_t begin = 0;
        for (std::size_t i = 0; i < runs; i += 2) {
            if (i + 1 < runs) {
                merge_adjacent(rows, scratch, begin, ends[i], ends[i + 1], comparator);
            }
            ends[merged++] = ends[std::min(i + 1, runs - 1)];
            begin = ends[merged - 1];
        }
        runs = merged;
    }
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

    // The scan stops once stretches outnumber one per 64 rows (between 2 and 64), about two comparisons per stretch on random keys, and the ordinary merge sort runs.
    RunEnds ends{};
    const std::size_t limit = std::clamp<std::size_t>(count / 64, 2, max_natural_runs);
    if (const std::size_t runs = find_natural_runs(rows, count, comparator, ends, limit); runs > 0) {
        merge_natural_runs(rows, scratch, ends, runs, comparator);
        return;
    }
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
