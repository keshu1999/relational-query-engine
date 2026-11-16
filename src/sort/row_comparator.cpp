#include "rqe/sort/row_comparator.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>

namespace rqe {

namespace {

template <typename T>
int compare_ordered(const T& left, const T& right) {
    if (left < right) {
        return -1;
    }
    if (right < left) {
        return 1;
    }
    return 0;
}

// Preconditions: both values are non-NULL and have the same declared type.
int compare_non_null(const Value& left, const Value& right) {
    switch (left.type()) {
        case DataType::Int64:
            return compare_ordered(
                std::get<std::int64_t>(left.storage()),
                std::get<std::int64_t>(right.storage())
            );

        case DataType::Double: {
            const double lhs = std::get<double>(left.storage());
            const double rhs = std::get<double>(right.storage());

            const bool lhs_nan = std::isnan(lhs);
            const bool rhs_nan = std::isnan(rhs);

            if (lhs_nan || rhs_nan) {
                if (lhs_nan && rhs_nan) {
                    return 0;
                }
                return lhs_nan ? 1 : -1;
            }
            return compare_ordered(lhs, rhs);
        }

        case DataType::Boolean:
            return compare_ordered(
                std::get<bool>(left.storage()),
                std::get<bool>(right.storage())
            );

        case DataType::String:
            return compare_ordered(
                std::get<ValueString>(left.storage()),
                std::get<ValueString>(right.storage())
            );
    }
    throw std::invalid_argument("Unsupported sort value type");
}

}

int compare_values(const Value& left, const Value& right) {
    if (left.is_null() || right.is_null() || left.type() != right.type()) {
        throw std::invalid_argument("compare_values requires two non-NULL values of one type");
    }
    return compare_non_null(left, right);
}

RowComparator::RowComparator(Schema schema, SortKey key, ExecutionStats& stats)
    : schema_(std::move(schema)),
      key_(std::move(key)),
      stats_(stats) {
    for (const auto& column : key_) {
        if (column.index >= schema_.column_count()) {
            throw std::invalid_argument(
                "Sort key column index out of range: " +
                std::to_string(column.index));
        }
    }
}

void RowComparator::validate_row(const Row& row) const {
    schema_.validate(row);
}

int RowComparator::compare(const Row& left, const Row& right) const {
    std::size_t offset = 0;
    return compare_from(left, right, 0, offset);
}

std::size_t RowComparator::key_arity() const noexcept {
    return key_.size();
}

int RowComparator::compare_from(const Row& left, const Row& right, std::size_t from, std::size_t& offset) const {
    if (
        left.column_count() != schema_.column_count() ||
        right.column_count() != schema_.column_count()
    ) {
        throw std::invalid_argument("Compared row width does not match schema");
    }

    stats_.row_comparisons++;

    // Key columns are compared in priority order, and the first difference decides.
    for (offset = from; offset < key_.size(); offset++) {
        const auto& key_column = key_[offset];
        const auto& column = schema_.column(key_column.index);
        const auto& lhs = left.value(key_column.index);
        const auto& rhs = right.value(key_column.index);

        if (lhs.type() != column.type || rhs.type() != column.type) {
            throw std::invalid_argument(
                "Sort value type mismatch at column " +
                std::to_string(key_column.index)
            );
        }

        const bool lhs_null = lhs.is_null();
        const bool rhs_null = rhs.is_null();

        if (!column.nullable && (lhs_null || rhs_null)) {
            throw std::invalid_argument(
                "NULL in non-nullable sort column " +
                std::to_string(key_column.index)
            );
        }

        stats_.key_column_comparisons++;

        if (lhs_null || rhs_null) {
            if (lhs_null && rhs_null) {
                continue;
            }

            const int result = lhs_null ? -1 : 1;

            return key_column.null_order == NullOrder::First ? result : -result;
        }

        const int result = compare_non_null(lhs, rhs);

        if (result != 0) {
            return key_column.direction == SortDirection::Ascending ? result : -result;
        }
    }
    return 0;
}

int RowComparator::compare_coded(const Row& left, std::size_t left_offset, const Row& right, std::size_t right_offset,
                                 std::size_t& loser_offset) const {
    // An offset beyond the key, such as unknown_offset, carries no information.
    if (left_offset > key_.size() || right_offset > key_.size()) {
        return compare_from(left, right, 0, loser_offset);
    }
    // Different offsets decide by themselves, and two offsets at the arity mean both keys equal the base's, so they tie.
    if (left_offset != right_offset || left_offset >= key_.size()) {
        stats_.row_comparisons++;
        stats_.offset_decided_comparisons++;
        loser_offset = std::min(left_offset, right_offset);
        return left_offset == right_offset ? 0 : left_offset > right_offset ? -1 : 1;
    }
    return compare_from(left, right, left_offset, loser_offset);
}

bool RowComparator::operator()(const Row& left, const Row& right) const {
    return compare(left, right) < 0;
}

}
