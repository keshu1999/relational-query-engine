#ifndef RQE_TESTS_PLANS_UNIVERSITY_ORACLE_HPP
#define RQE_TESTS_PLANS_UNIVERSITY_ORACLE_HPP

#include "rqe/data/row.hpp"
#include "rqe/execution/execution_context.hpp"
#include "rqe/execution/plan.hpp"
#include "common/test_helpers.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace rqe::test {

// One row rendered column by column, so results compare as multisets of strings held outside the budget.
inline std::string describe(const Row& row, std::size_t begin = 0, std::size_t count = SIZE_MAX) {
    std::string text;
    const std::size_t end = std::min(row.column_count(), count == SIZE_MAX ? row.column_count() : begin + count);
    for (std::size_t i = begin; i < end; i++) {
        const auto& value = row.value(i);
        if (value.is_null()) {
            text += "NULL|";
        } else if (const auto* integer = std::get_if<std::int64_t>(&value.storage())) {
            text += std::to_string(*integer) + "|";
        } else {
            const auto& string = std::get<ValueString>(value.storage());
            text += std::string{string.data(), string.size()} + "|";
        }
    }
    return text;
}

// Reads a relation through its own iterator only, independently of Sort, Filter and MergeJoin.
// Rows keep their accounting state alive, so they stay valid after the reading context is gone.
inline std::vector<Row> read_relation(const Plan& relation) {
    ExecutionContext context{ExecutionOptions{std::size_t{64} * 1024 * 1024, ".", 42, false}};
    auto iterator = relation.make_iterator(context);
    std::vector<Row> rows;
    iterator->open();
    Row row;
    while (iterator->next(row)) {
        rows.push_back(std::move(row));
    }
    iterator->close();
    return rows;
}

inline std::optional<std::int64_t> integer_at(const Row& row, std::size_t column) {
    const auto& value = row.value(column);
    return value.is_null() ? std::nullopt : std::optional<std::int64_t>{std::get<std::int64_t>(value.storage())};
}

inline std::optional<std::string> string_at(const Row& row, std::size_t column) {
    const auto& value = row.value(column);
    if (value.is_null()) {
        return std::nullopt;
    }
    const auto& string = std::get<ValueString>(value.storage());
    return std::string{string.data(), string.size()};
}

// Nested-loop evaluation of the students-enrollment join on SQL equality of id, optionally keeping unmatched students.
inline std::vector<std::string> join_students(const std::vector<Row>& students, const std::vector<Row>& enrollment,
                                              bool keep_unmatched_students) {
    std::vector<std::string> rows;
    for (const auto& student : students) {
        bool matched = false;
        for (const auto& course : enrollment) {
            const auto id = integer_at(course, 0);
            if (id && *id == *integer_at(student, 0)) {
                rows.push_back(describe(student) + describe(course));
                matched = true;
            }
        }
        if (!matched && keep_unmatched_students) {
            rows.push_back(describe(student) + "NULL|NULL|NULL|");
        }
    }
    std::sort(rows.begin(), rows.end());
    return rows;
}

// Streams the plan, requiring the given column to be non-decreasing with NULLs last, and returns its rows sorted for multiset comparison.
inline std::vector<std::string> run_query(const Plan& plan, ExecutionContext& context, std::size_t order_column) {
    auto iterator = plan.make_iterator(context);
    iterator->open();
    std::vector<std::string> rows;
    std::optional<std::optional<std::int64_t>> previous;
    Row row;
    while (iterator->next(row)) {
        const auto key = integer_at(row, order_column);
        if (previous) {
            const bool ordered = !*previous ? !key : (!key || **previous <= *key);
            require(ordered, "query output is out of key order");
        }
        previous = key;
        rows.push_back(describe(row));
    }
    iterator->close();
    std::sort(rows.begin(), rows.end());
    return rows;
}

}

#endif
