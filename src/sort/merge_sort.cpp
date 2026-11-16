#include "rqe/sort/merge_sort.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <utility>
#include <vector>

namespace rqe {

namespace {

// The key offsets a sort fills and their merge scratch, or neither, when every comparison reads key columns from the first.
template <typename OffsetVector>
struct Offsets {
    OffsetVector* codes = nullptr;
    OffsetVector* scratch = nullptr;

    explicit operator bool() const noexcept { return codes != nullptr; }
    [[nodiscard]] std::size_t get(std::size_t index) const { return key_offset((*codes)[index]); }
    void set(std::size_t index, std::size_t offset) { (*codes)[index] = key_offset_code(offset); }
};

template <typename Vector>
void reverse_range(Vector& values, std::size_t begin, std::size_t end) {
    std::reverse(values.begin() + static_cast<std::ptrdiff_t>(begin), values.begin() + static_cast<std::ptrdiff_t>(end));
}

template <typename Vector>
void rotate_range(Vector& values, std::size_t begin, std::size_t middle, std::size_t end) {
    std::rotate(values.begin() + static_cast<std::ptrdiff_t>(begin), values.begin() + static_cast<std::ptrdiff_t>(middle),
                values.begin() + static_cast<std::ptrdiff_t>(end));
}

// Merges [begin, middle) and [middle, end).
// With offsets, both heads stay coded against the last row written, so a merge step often reads no key column.
template <typename RowVector, typename OffsetVector>
void merge_ranges(
    RowVector& rows,
    RowVector& scratch,
    std::size_t begin,
    std::size_t middle,
    std::size_t end,
    const RowComparator& comparator,
    Offsets<OffsetVector>& offsets
) {
    std::size_t left = begin;
    std::size_t right = middle;
    std::size_t output = begin;
    std::size_t left_offset = offsets ? offsets.get(left) : RowComparator::unknown_offset;
    std::size_t right_offset = offsets ? offsets.get(right) : RowComparator::unknown_offset;

    while (left < middle && right < end) {
        std::size_t loser = 0;
        const bool left_first = offsets ? comparator.compare_coded(rows[left], left_offset, rows[right], right_offset, loser) <= 0
                                        : comparator.compare(rows[left], rows[right]) <= 0;
        if (left_first) {
            if (offsets) {
                (*offsets.scratch)[output] = key_offset_code(left_offset);
                right_offset = loser;
                left_offset = left + 1 < middle ? offsets.get(left + 1) : 0;
            }
            scratch[output] = std::move(rows[left]);
            left++;
        } else {
            if (offsets) {
                (*offsets.scratch)[output] = key_offset_code(right_offset);
                left_offset = loser;
                right_offset = right + 1 < end ? offsets.get(right + 1) : 0;
            }
            scratch[output] = std::move(rows[right]);
            right++;
        }
        output++;
    }

    // The first row left over is coded against the last row written, and the rest against their own predecessors.
    for (bool first = true; left < middle; first = false) {
        if (offsets) {
            (*offsets.scratch)[output] = first ? key_offset_code(left_offset) : (*offsets.codes)[left];
        }
        scratch[output] = std::move(rows[left]);
        left++;
        output++;
    }

    for (bool first = true; right < end; first = false) {
        if (offsets) {
            (*offsets.scratch)[output] = first ? key_offset_code(right_offset) : (*offsets.codes)[right];
        }
        scratch[output] = std::move(rows[right]);
        right++;
        output++;
    }

    for (std::size_t index = begin; index < end; index++) {
        rows[index] = std::move(scratch[index]);
        if (offsets) {
            (*offsets.codes)[index] = (*offsets.scratch)[index];
        }
    }
}

template <typename RowVector, typename OffsetVector>
void sort_range(
    RowVector& rows,
    RowVector& scratch,
    std::size_t begin,
    std::size_t end,
    const RowComparator& comparator,
    Offsets<OffsetVector>& offsets
) {
    if (end - begin < 2) {
        if (offsets && end > begin) {
            offsets.set(begin, 0);
        }
        return;
    }

    const std::size_t middle = begin + (end - begin) / 2;

    sort_range(rows, scratch, begin, middle, comparator, offsets);
    sort_range(rows, scratch, middle, end, comparator, offsets);

    merge_ranges(rows, scratch, begin, middle, end, comparator, offsets);
}

// A batch with at most this many ordered stretches merges them pairwise, so sorted input costs one comparison per row.
constexpr std::size_t max_natural_runs = 64;

using RunEnds = std::array<std::size_t, max_natural_runs>;

// Finds the maximal ordered stretches from the front and returns how many there are, or zero once there are more than limit.
// Leading ties join whichever direction follows them, and each pair of neighbors is compared once.
// A falling stretch reverses each group of equal keys as the scan leaves it, then reverses whole, so ties keep their input order.
// Offsets record each neighbor pair's first difference, and a falling stretch's pairs simply reverse, since equal keys stay grouped.
template <typename RowVector, typename OffsetVector>
std::size_t find_natural_runs(RowVector& rows, std::size_t count, const RowComparator& comparator, RunEnds& ends,
                              std::size_t limit, Offsets<OffsetVector>& offsets) {
    std::size_t runs = 0;
    std::size_t begin = 0;
    const auto record = [&](std::size_t index, std::size_t offset) {
        if (offsets) {
            offsets.set(index, offset);
        }
    };
    while (begin < count) {
        if (runs == limit) {
            return 0;
        }
        record(begin, 0);
        std::size_t end = begin + 1;
        std::size_t offset = 0;
        int order = 0;
        while (end < count && (order = comparator.compare_from(rows[end - 1], rows[end], 0, offset)) == 0) {
            record(end, offset);
            end++;
        }
        if (order < 0) {
            record(end, offset);
            for (end++; end < count && comparator.compare_from(rows[end - 1], rows[end], 0, offset) <= 0; end++) {
                record(end, offset);
            }
        } else if (order > 0) {
            std::size_t group = begin;
            while (order > 0) {
                record(end, offset);
                reverse_range(rows, group, end);
                group = end++;
                order = 0;
                while (end < count && (order = comparator.compare_from(rows[end - 1], rows[end], 0, offset)) == 0) {
                    record(end, offset);
                    end++;
                }
            }
            reverse_range(rows, group, end);
            reverse_range(rows, begin, end);
            if (offsets) {
                reverse_range(*offsets.codes, begin + 1, end);
            }
        }
        ends[runs++] = end;
        begin = end;
    }
    return runs;
}

// Merges two adjacent sorted stretches, first checking whether they are already in order or entirely in reverse order.
// Moving the right stretch in front is stable only when its every key is strictly smaller, so equal keys never swap.
// Either check's comparison also gives the offset where the two stretches now meet.
template <typename RowVector, typename OffsetVector>
void merge_adjacent(RowVector& rows, RowVector& scratch, std::size_t begin, std::size_t middle, std::size_t end,
                    const RowComparator& comparator, Offsets<OffsetVector>& offsets) {
    std::size_t offset = 0;
    if (comparator.compare_from(rows[middle - 1], rows[middle], 0, offset) <= 0) {
        if (offsets) {
            offsets.set(middle, offset);
        }
        return;
    }
    if (comparator.compare_from(rows[end - 1], rows[begin], 0, offset) < 0) {
        rotate_range(rows, begin, middle, end);
        if (offsets) {
            rotate_range(*offsets.codes, begin, middle, end);
            offsets.set(begin, 0);
            offsets.set(begin + end - middle, offset);
        }
        return;
    }
    merge_ranges(rows, scratch, begin, middle, end, comparator, offsets);
}

// Merges neighboring stretches in rounds, always left before right, until one remains.
template <typename RowVector, typename OffsetVector>
void merge_natural_runs(RowVector& rows, RowVector& scratch, RunEnds& ends, std::size_t runs,
                        const RowComparator& comparator, Offsets<OffsetVector>& offsets) {
    while (runs > 1) {
        std::size_t merged = 0;
        std::size_t begin = 0;
        for (std::size_t i = 0; i < runs; i += 2) {
            if (i + 1 < runs) {
                merge_adjacent(rows, scratch, begin, ends[i], ends[i + 1], comparator, offsets);
            }
            ends[merged++] = ends[std::min(i + 1, runs - 1)];
            begin = ends[merged - 1];
        }
        runs = merged;
    }
}

template <typename RowVector, typename OffsetVector>
void stable_merge_sort_impl(RowVector& rows, std::size_t count, const RowComparator& comparator, OffsetVector* codes) {
    // Validate before any row moves, because a late comparison failure could discard rows already moved into scratch.
    for (std::size_t i = 0; i < count; i++) {
        comparator.validate_row(rows[i]);
    }

    // Offsets and scratch are allocated before anything moves, so a failed allocation leaves the input as it was.
    if (codes) {
        codes->assign(count, 0);
    }
    if (count < 2) {
        return;
    }

    RowVector scratch(count, rows.get_allocator());
    OffsetVector offset_scratch(codes ? count : 0, codes ? codes->get_allocator() : typename OffsetVector::allocator_type{});
    Offsets<OffsetVector> offsets{codes, codes ? &offset_scratch : nullptr};

    // The scan stops once stretches outnumber one per 64 rows (between 2 and 64), about two comparisons per stretch on random keys, and the ordinary merge sort runs.
    RunEnds ends{};
    const std::size_t limit = std::clamp<std::size_t>(count / 64, 2, max_natural_runs);
    if (const std::size_t runs = find_natural_runs(rows, count, comparator, ends, limit, offsets); runs > 0) {
        merge_natural_runs(rows, scratch, ends, runs, comparator, offsets);
        return;
    }
    sort_range(rows, scratch, 0, count, comparator, offsets);
}

}

void stable_merge_sort(std::vector<Row>& rows, const RowComparator& comparator) {
    stable_merge_sort_impl(rows, rows.size(), comparator, static_cast<std::vector<std::uint8_t>*>(nullptr));
}

void stable_merge_sort(std::vector<Row>& rows, const RowComparator& comparator, std::vector<std::uint8_t>& offsets) {
    stable_merge_sort_impl(rows, rows.size(), comparator, &offsets);
}

void stable_merge_sort(BudgetedRows& rows, const RowComparator& comparator) {
    stable_merge_sort_impl(rows, rows.size(), comparator, static_cast<KeyOffsets*>(nullptr));
}

void stable_merge_sort(BudgetedRows& rows, std::size_t count, const RowComparator& comparator) {
    if (count > rows.size()) {
        throw std::invalid_argument("Sort prefix is longer than the rows");
    }
    stable_merge_sort_impl(rows, count, comparator, static_cast<KeyOffsets*>(nullptr));
}

void stable_merge_sort(BudgetedRows& rows, std::size_t count, const RowComparator& comparator, KeyOffsets& offsets) {
    if (count > rows.size()) {
        throw std::invalid_argument("Sort prefix is longer than the rows");
    }
    stable_merge_sort_impl(rows, count, comparator, &offsets);
}

}
