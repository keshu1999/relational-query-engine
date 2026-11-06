#ifndef RQE_SORT_KEY_COMPARATOR_HPP
#define RQE_SORT_KEY_COMPARATOR_HPP

#include "rqe/data/row.hpp"
#include "rqe/data/schema.hpp"
#include "rqe/execution/execution_stats.hpp"
#include "rqe/sort/sort_key.hpp"

namespace rqe {

// Orders a row of one schema against a row of another by pairing their key columns in order, as two sorted merge inputs require.
// The constructor rejects keys of different lengths, out-of-range columns, mismatched column types, and differing directions or NULL orders.
class KeyComparator {
public:
    KeyComparator(const Schema& left, SortKey left_key, const Schema& right, SortKey right_key,
                  ExecutionStats& stats);

    // Returns -1, 0, or 1 like RowComparator::compare, where NULLs tie with each other, and updates the borrowed statistics.
    [[nodiscard]] int compare(const Row& left, const Row& right) const;

    // True when a key column is NULL, so the row cannot satisfy SQL equality.
    [[nodiscard]] bool left_key_has_null(const Row& row) const;
    [[nodiscard]] bool right_key_has_null(const Row& row) const;

    [[nodiscard]] const SortKey& left_key() const noexcept;
    [[nodiscard]] const SortKey& right_key() const noexcept;

private:
    SortKey left_key_;
    SortKey right_key_;
    ExecutionStats& stats_;
};

}

#endif
