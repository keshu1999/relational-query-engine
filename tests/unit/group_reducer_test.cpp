#include "rqe/grouping/group_reducer.hpp"
#include "rqe/execution/memory_budget.hpp"
#include "common/test_helpers.hpp"

#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

namespace {
using namespace rqe;
using rqe::test::check_row;
using rqe::test::require;
using rqe::test::require_throws;

// (group INT64 nullable, a INT64 nullable, label STRING, score DOUBLE)
Schema make_schema() {
    return Schema{{{"group", DataType::Int64, true}, {"a", DataType::Int64, true},
                   {"label", DataType::String}, {"score", DataType::Double}}};
}

Value null_int() {
    return Value::null(DataType::Int64);
}

Row input(Value group, Value a, std::string_view label, double score) {
    return Row{{std::move(group), std::move(a), Value{label}, Value{score}}};
}

void test_schemas_and_validation() {
    const auto schema = make_schema();
    GroupReducer reducer{schema, SortKey{KeyColumn{0, SortDirection::Descending}},
                         Grouping::aggregate({Aggregate::count_rows("rows"), Aggregate::count(1, "count_a"),
                                              Aggregate::sum(1, "sum_a"), Aggregate::min(2, "min_label"),
                                              Aggregate::max(3, "max_score"), Aggregate::average(1, "avg_a")})};
    const auto& output = reducer.output_schema();
    require(output.column_count() == 7, "output must hold the key and one column per aggregate");
    require(output.column(0).name == "group" && output.column(0).nullable, "key column must keep its definition");
    require(output.column(1).type == DataType::Int64 && !output.column(1).nullable, "COUNT(*) is a non-NULL Int64");
    require(output.column(2).type == DataType::Int64 && !output.column(2).nullable, "COUNT(a) is a non-NULL Int64");
    require(output.column(3).type == DataType::Int64 && output.column(3).nullable, "SUM over a nullable column is nullable");
    require(output.column(4).type == DataType::String && !output.column(4).nullable,
            "MIN over a non-nullable column is never NULL");
    require(output.column(6).type == DataType::Double && output.column(6).nullable, "AVG is a nullable Double");
    require(reducer.intermediate_schema().column_count() == 8, "AVG must keep a partial sum and count");
    require(reducer.intermediate_key().size() == 1 && reducer.intermediate_key()[0].index == 0 &&
            reducer.intermediate_key()[0].direction == SortDirection::Descending,
            "intermediate key must address the leading key columns with the original order");

    GroupReducer distinct{schema, SortKey{KeyColumn{2}}, Grouping::distinct()};
    require(distinct.output_schema().column_count() == 4 && distinct.intermediate_key()[0].index == 2,
            "Distinct must keep the input schema and key");

    require_throws<std::invalid_argument>([&] {
        GroupReducer bad{schema, SortKey{KeyColumn{4}}, Grouping::distinct()};
    }, "out-of-range key accepted");
    require_throws<std::invalid_argument>([&] {
        GroupReducer bad{schema, SortKey{KeyColumn{0}}, Grouping::aggregate({Aggregate::count(9, "c")})};
    }, "out-of-range aggregate column accepted");
    require_throws<std::invalid_argument>([&] {
        GroupReducer bad{schema, SortKey{KeyColumn{0}}, Grouping::aggregate({Aggregate::sum(2, "s")})};
    }, "SUM over a string accepted");
    require_throws<std::invalid_argument>([&] {
        GroupReducer bad{schema, SortKey{KeyColumn{0}}, Grouping{Grouping::Mode::Distinct, {Aggregate::count_rows("c")}, {}}};
    }, "Distinct with aggregates accepted");
    require_throws<std::invalid_argument>([&] {
        GroupReducer bad{schema, SortKey{KeyColumn{0}}, Grouping{Grouping::Mode::Aggregate, {Aggregate::count_rows("c")}, "n"}};
    }, "a row count column on an aggregate grouping accepted");
}

void test_count_semantics_with_nulls() {
    MemoryBudget budget{65536};
    GroupReducer reducer{make_schema(), SortKey{KeyColumn{0}},
                         Grouping::aggregate({Aggregate::count_rows("rows"), Aggregate::count(1, "count_a"),
                                              Aggregate::sum(1, "sum_a"), Aggregate::average(1, "avg_a")})};
    // A group whose A values are all NULL still exists, with COUNT(A) zero and NULL SUM and AVG.
    auto group = reducer.initialize(input(Value{7}, null_int(), "x", 1.0), budget);
    reducer.combine(group, reducer.initialize(input(Value{7}, null_int(), "y", 2.0), budget));
    auto output = reducer.finalize(std::move(group), budget);
    check_row(output, Row{{Value{7}, Value{std::int64_t{2}}, Value{std::int64_t{0}}, null_int(),
                           Value::null(DataType::Double)}});

    group = reducer.initialize(input(null_int(), Value{4}, "x", 1.0), budget);
    reducer.combine(group, reducer.initialize(input(null_int(), null_int(), "y", 2.0), budget));
    reducer.combine(group, reducer.initialize(input(null_int(), Value{5}, "z", 3.0), budget));
    output = reducer.finalize(std::move(group), budget);
    check_row(output, Row{{null_int(), Value{std::int64_t{3}}, Value{std::int64_t{2}}, Value{std::int64_t{9}},
                           Value{4.5}}});
}

void test_partial_states_combine_as_states() {
    MemoryBudget budget{65536};
    GroupReducer reducer{make_schema(), SortKey{KeyColumn{0}},
                         Grouping::aggregate({Aggregate::count(1, "count_a"), Aggregate::min(2, "min_label"),
                                              Aggregate::max(2, "max_label"), Aggregate::sum(3, "sum_score")})};
    // Two partial groups, as two runs would hold them, must add their counts rather than count two rows.
    auto left = reducer.initialize(input(Value{1}, Value{1}, "m", 0.5), budget);
    reducer.combine(left, reducer.initialize(input(Value{1}, Value{2}, "c", 0.25), budget));
    auto right = reducer.initialize(input(Value{1}, Value{3}, "z", 1.0), budget);
    reducer.combine(right, reducer.initialize(input(Value{1}, null_int(), "a", 2.0), budget));
    reducer.combine(left, std::move(right));
    require(right.column_count() == 0, "combine must consume the absorbed row");
    check_row(reducer.finalize(std::move(left), budget),
              Row{{Value{1}, Value{std::int64_t{3}}, Value{"a"}, Value{"z"}, Value{3.75}}});
}

void test_distinct_and_overflow() {
    MemoryBudget budget{65536};
    GroupReducer distinct{make_schema(), SortKey{KeyColumn{0}}, Grouping::distinct()};
    auto first = distinct.initialize(input(Value{1}, Value{10}, "first", 1.0), budget);
    distinct.combine(first, distinct.initialize(input(Value{1}, Value{20}, "second", 2.0), budget));
    check_row(distinct.finalize(std::move(first), budget), input(Value{1}, Value{10}, "first", 1.0));

    // A counted distinct keeps the first row and appends how many input rows it stands for.
    GroupReducer counted{make_schema(), SortKey{KeyColumn{0}}, Grouping::distinct("rows")};
    require(counted.output_schema().column_count() == 5 && counted.output_schema().column(4).name == "rows" &&
            counted.intermediate_key().front().index == 0, "a counted distinct has the wrong schema or key");
    auto kept = counted.initialize(input(Value{1}, Value{10}, "first", 1.0), budget);
    counted.combine(kept, counted.initialize(input(Value{1}, Value{20}, "second", 2.0), budget));
    counted.combine(kept, counted.initialize(input(Value{1}, Value{30}, "third", 3.0), budget));
    check_row(counted.finalize(std::move(kept), budget),
              Row{{Value{1}, Value{10}, Value{"first"}, Value{1.0}, Value{std::int64_t{3}}}});

    GroupReducer sum{make_schema(), SortKey{KeyColumn{0}}, Grouping::aggregate({Aggregate::sum(1, "s")})};
    auto group = sum.initialize(input(Value{1}, Value{std::numeric_limits<std::int64_t>::max()}, "x", 0.0), budget);
    require_throws<std::overflow_error>([&] {
        sum.combine(group, sum.initialize(input(Value{1}, Value{1}, "y", 0.0), budget));
    }, "SUM overflow was not detected");
    require_throws<std::invalid_argument>([&] {
        (void)sum.initialize(Row{{Value{1}}}, budget);
    }, "malformed input row accepted");
}

void test_budget_release() {
    MemoryBudget budget{65536};
    {
        GroupReducer reducer{make_schema(), SortKey{KeyColumn{2}},
                             Grouping::aggregate({Aggregate::average(3, "avg_score")})};
        auto group = reducer.initialize(input(Value{1}, Value{1}, std::string(200, 'k'), 1.0), budget);
        require(budget.used_bytes() > 0, "intermediate rows must use the supplied budget");
        auto output = reducer.finalize(std::move(group), budget);
    }
    require(budget.used_bytes() == 0, "reducer rows leaked budget");
}
}

int main() {
    return rqe::test::run_tests({
        {"schemas and validation", test_schemas_and_validation},
        {"count semantics with NULLs", test_count_semantics_with_nulls},
        {"partial states combine as states", test_partial_states_combine_as_states},
        {"distinct and overflow", test_distinct_and_overflow},
        {"budget release", test_budget_release},
    });
}
