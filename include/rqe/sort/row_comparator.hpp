#ifndef RQE_SORT_ROW_COMPARATOR_HPP
#define RQE_SORT_ROW_COMPARATOR_HPP

#include "rqe/data/row.hpp"
#include "rqe/data/schema.hpp"
#include "rqe/execution/execution_stats.hpp"
#include "rqe/sort/sort_key.hpp"

#include <cstddef>
#include <cstdint>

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

    // An offset-value code's offset for a row whose code is not known, which makes compare_coded() compare every key column.
    static constexpr std::size_t unknown_offset = static_cast<std::size_t>(-1);

    // The number of key columns, which is also the offset of a row whose key equals its base's.
    [[nodiscard]] std::size_t key_arity() const noexcept;

    // Like compare(), but starts at key position from, before which the caller knows both keys are equal.
    // Sets offset to the first key position where the rows differ, or key_arity() when their keys are equal.
    [[nodiscard]] int compare_from(const Row& left, const Row& right, std::size_t from, std::size_t& offset) const;

    // Orders two rows whose offsets are the first key positions where each differs from one base row that sorts at or before both.
    // Different offsets decide without reading a column, because the larger offset shares a longer prefix with the base and so sorts first.
    // Equal offsets compare columns from that position, and loser_offset receives the loser's offset relative to the winner.
    // An offset beyond key_arity(), such as unknown_offset, compares every key column.
    [[nodiscard]] int compare_coded(const Row& left, std::size_t left_offset, const Row& right, std::size_t right_offset,
                                    std::size_t& loser_offset) const;

private:
    Schema schema_;
    SortKey key_;
    ExecutionStats& stats_;
};

// Key offsets stored in one byte, as sorted batches and run descriptors keep them.
// A stored key offset that is not known, which also stands for any offset of 255 or more.
inline constexpr std::uint8_t unknown_key_offset = 255;

[[nodiscard]] inline std::size_t key_offset(std::uint8_t code) noexcept {
    return code == unknown_key_offset ? RowComparator::unknown_offset : code;
}

[[nodiscard]] inline std::uint8_t key_offset_code(std::size_t offset) noexcept {
    return offset < unknown_key_offset ? static_cast<std::uint8_t>(offset) : unknown_key_offset;
}

}

#endif
