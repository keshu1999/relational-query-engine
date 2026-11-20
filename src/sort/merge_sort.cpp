#include "rqe/sort/merge_sort.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <optional>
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

// Merges the sorted stretches [r * run_rows, min(count, (r + 1) * run_rows)) at once through a tree of losers, ties going to the earlier stretch.
// With offsets each stretch's first row is coded 0 and every later row against the row before it, so losers stay coded against the winner.
// tree holds three entries per stretch: its position, a tree node's loser, and its offset against the last row written.
template <typename RowVector, typename OffsetVector, typename IndexVector>
void merge_cache_runs(RowVector& rows, RowVector& scratch, std::size_t count, std::size_t run_rows,
                      const RowComparator& comparator, Offsets<OffsetVector>& offsets, IndexVector& tree) {
    const std::size_t k = (count + run_rows - 1) / run_rows;
    std::size_t* const position = tree.data();
    std::size_t* const losers = position + k;
    std::size_t* const offset = losers + k;
    const auto exhausted = [&](std::size_t r) { return position[r] == std::min(count, (r + 1) * run_rows); };
    for (std::size_t r = 0; r < k; r++) {
        position[r] = r * run_rows;
        offset[r] = offsets ? 0 : RowComparator::unknown_offset;
    }
    const auto play = [&](std::size_t a, std::size_t b) {
        if (exhausted(a) || exhausted(b)) {
            return exhausted(a) && exhausted(b) ? std::min(a, b) : exhausted(a) ? b : a;
        }
        if (!offsets) {
            const int order = comparator.compare(rows[position[a]], rows[position[b]]);
            return order < 0 || (order == 0 && a < b) ? a : b;
        }
        std::size_t loser_offset = 0;
        const int order = comparator.compare_coded(rows[position[a]], offset[a], rows[position[b]], offset[b], loser_offset);
        const std::size_t winner = order < 0 || (order == 0 && a < b) ? a : b;
        offset[winner == a ? b : a] = loser_offset;
        return winner;
    };
    // Leaves k to 2k - 1 stand for stretches 0 to k - 1, as in LoserTree.
    const auto build = [&](const auto& self, std::size_t node) -> std::size_t {
        if (node >= k) {
            return node - k;
        }
        const std::size_t left = self(self, 2 * node);
        const std::size_t right = self(self, 2 * node + 1);
        const std::size_t winner = play(left, right);
        losers[node] = winner == left ? right : left;
        return winner;
    };
    std::size_t winner = build(build, 1);
    for (std::size_t out = 0; out < count; out++) {
        scratch[out] = std::move(rows[position[winner]]);
        if (offsets) {
            (*offsets.scratch)[out] = key_offset_code(offset[winner]);
        }
        position[winner]++;
        if (offsets && !exhausted(winner)) {
            offset[winner] = offsets.get(position[winner]);
        }
        for (std::size_t node = (winner + k) / 2; node >= 1; node /= 2) {
            const std::size_t next = play(losers[node], winner);
            losers[node] = next == winner ? losers[node] : winner;
            winner = next;
        }
    }
    for (std::size_t i = 0; i < count; i++) {
        rows[i] = std::move(scratch[i]);
        if (offsets) {
            (*offsets.codes)[i] = (*offsets.scratch)[i];
        }
    }
}

template <typename RowVector, typename OffsetVector>
std::size_t stable_merge_sort_impl(RowVector& rows, std::size_t count, const RowComparator& comparator, OffsetVector* codes,
                                   std::size_t cache_rows = 0) {
    // Validate before any row moves, because a late comparison failure could discard rows already moved into scratch.
    for (std::size_t i = 0; i < count; i++) {
        comparator.validate_row(rows[i]);
    }

    // Offsets and scratch are allocated before anything moves, so a failed allocation leaves the input as it was.
    if (codes) {
        codes->assign(count, 0);
    }
    if (count < 2) {
        return 0;
    }

    RowVector scratch(count, rows.get_allocator());
    OffsetVector offset_scratch(codes ? count : 0, codes ? codes->get_allocator() : typename OffsetVector::allocator_type{});
    Offsets<OffsetVector> offsets{codes, codes ? &offset_scratch : nullptr};

    // The scan stops once stretches outnumber one per 64 rows, and never more than 64, at about two comparisons per stretch on random keys.
    // The ordinary merge sort then runs.
    RunEnds ends{};
    const std::size_t limit = std::clamp<std::size_t>(count / 64, 2, max_natural_runs);
    if (const std::size_t runs = find_natural_runs(rows, count, comparator, ends, limit, offsets); runs > 0) {
        merge_natural_runs(rows, scratch, ends, runs, comparator, offsets);
        return 0;
    }
    // Cache-sized stretches need a little bookkeeping, allocated before any stretch sorts, and without it the rows sort whole.
    if (cache_rows > 1 && count > cache_rows) {
        using IndexAllocator = typename std::allocator_traits<typename RowVector::allocator_type>::template rebind_alloc<std::size_t>;
        const std::size_t stretches = (count + cache_rows - 1) / cache_rows;
        std::optional<std::vector<std::size_t, IndexAllocator>> tree;
        try {
            tree.emplace(3 * stretches, 0, IndexAllocator(rows.get_allocator()));
        } catch (const std::bad_alloc&) {
        }
        if (tree) {
            for (std::size_t begin = 0; begin < count; begin += cache_rows) {
                sort_range(rows, scratch, begin, std::min(count, begin + cache_rows), comparator, offsets);
            }
            merge_cache_runs(rows, scratch, count, cache_rows, comparator, offsets, *tree);
            return stretches;
        }
    }
    sort_range(rows, scratch, 0, count, comparator, offsets);
    return 0;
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

std::size_t stable_merge_sort(BudgetedRows& rows, std::size_t count, const RowComparator& comparator, std::size_t cache_rows) {
    if (count > rows.size()) {
        throw std::invalid_argument("Sort prefix is longer than the rows");
    }
    return stable_merge_sort_impl(rows, count, comparator, static_cast<KeyOffsets*>(nullptr), cache_rows);
}

std::size_t stable_merge_sort(BudgetedRows& rows, std::size_t count, const RowComparator& comparator, KeyOffsets& offsets,
                              std::size_t cache_rows) {
    if (count > rows.size()) {
        throw std::invalid_argument("Sort prefix is longer than the rows");
    }
    return stable_merge_sort_impl(rows, count, comparator, &offsets, cache_rows);
}

std::size_t stable_merge_sort(std::vector<Row>& rows, const RowComparator& comparator, std::size_t cache_rows) {
    return stable_merge_sort_impl(rows, rows.size(), comparator, static_cast<std::vector<std::uint8_t>*>(nullptr),
                                  cache_rows);
}

std::size_t stable_merge_sort(std::vector<Row>& rows, const RowComparator& comparator, std::vector<std::uint8_t>& offsets,
                              std::size_t cache_rows) {
    return stable_merge_sort_impl(rows, rows.size(), comparator, &offsets, cache_rows);
}

}
