#include "rqe/sort/key_comparator.hpp"
#include "rqe/sort/row_comparator.hpp"

#include <stdexcept>
#include <string>
#include <utility>

namespace rqe {

namespace {

bool has_null(const Row& row, const SortKey& key) {
    for (const auto& column : key) {
        if (row.value(column.index).is_null()) {
            return true;
        }
    }
    return false;
}

}

KeyComparator::KeyComparator(const Schema& left, SortKey left_key, const Schema& right, SortKey right_key,
                             ExecutionStats& stats)
    : left_key_(std::move(left_key)), right_key_(std::move(right_key)), stats_(stats) {
    if (left_key_.size() != right_key_.size()) {
        throw std::invalid_argument("Merge keys must have the same number of columns");
    }
    for (std::size_t i = 0; i < left_key_.size(); i++) {
        const auto& left_column = left_key_[i];
        const auto& right_column = right_key_[i];
        if (left_column.index >= left.column_count() || right_column.index >= right.column_count()) {
            throw std::invalid_argument("Merge key column index out of range at position " + std::to_string(i));
        }
        if (left.column(left_column.index).type != right.column(right_column.index).type) {
            throw std::invalid_argument("Merge key column types differ at position " + std::to_string(i));
        }
        if (left_column.direction != right_column.direction || left_column.null_order != right_column.null_order) {
            throw std::invalid_argument("Merge keys must share directions and NULL orders at position " +
                                        std::to_string(i));
        }
    }
}

int KeyComparator::compare(const Row& left, const Row& right) const {
    stats_.row_comparisons++;
    for (std::size_t i = 0; i < left_key_.size(); i++) {
        const auto& key_column = left_key_[i];
        const auto& lhs = left.value(key_column.index);
        const auto& rhs = right.value(right_key_[i].index);
        stats_.key_column_comparisons++;
        if (lhs.is_null() || rhs.is_null()) {
            if (lhs.is_null() && rhs.is_null()) {
                continue;
            }
            const int result = lhs.is_null() ? -1 : 1;
            return key_column.null_order == NullOrder::First ? result : -result;
        }
        const int result = compare_values(lhs, rhs);
        if (result != 0) {
            return key_column.direction == SortDirection::Ascending ? result : -result;
        }
    }
    return 0;
}

bool KeyComparator::left_key_has_null(const Row& row) const {
    return has_null(row, left_key_);
}

bool KeyComparator::right_key_has_null(const Row& row) const {
    return has_null(row, right_key_);
}

const SortKey& KeyComparator::left_key() const noexcept {
    return left_key_;
}

const SortKey& KeyComparator::right_key() const noexcept {
    return right_key_;
}

}
