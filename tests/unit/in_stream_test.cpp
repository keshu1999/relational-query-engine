#include "rqe/operator/in_stream.hpp"
#include "rqe/operator/scan.hpp"
#include "rqe/operator/sort.hpp"
#include "rqe/execution/execution_context.hpp"
#include "common/execution_helpers.hpp"
#include "common/test_helpers.hpp"

#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace rqe;
using rqe::test::check_rows;
using rqe::test::execute;
using rqe::test::require;
using rqe::test::require_throws;

// (b INT64 nullable, a INT64 nullable, tag STRING)
Schema make_schema() {
    return Schema{{{"b", DataType::Int64, true}, {"a", DataType::Int64, true}, {"tag", DataType::String}}};
}

Value null_int() {
    return Value::null(DataType::Int64);
}

Row row(Value b, Value a, const char* tag) {
    return Row{{std::move(b), std::move(a), Value{tag}}};
}

Value count(std::int64_t value) {
    return Value{value};
}

std::unique_ptr<Plan> scan(std::vector<Row> rows) {
    return std::make_unique<ScanPlan>(make_schema(), std::move(rows));
}

// Input sorted on b ascending with NULLs last, covering duplicates, an all-NULL-A group and a NULL key group.
std::vector<Row> sorted_input() {
    return {row(Value{1}, Value{5}, "p"), row(Value{1}, null_int(), "q"), row(Value{1}, Value{5}, "r"),
            row(Value{2}, null_int(), "s"), row(Value{2}, null_int(), "t"),
            row(Value{3}, Value{8}, "u"),
            row(null_int(), Value{9}, "v"), row(null_int(), null_int(), "w")};
}

void test_grouped_count_with_nulls() {
    ExecutionContext context{ExecutionOptions{65536, ".", 42, false}};
    InStreamPlan plan{scan(sorted_input()), SortKey{KeyColumn{0}},
                      Grouping::aggregate({Aggregate::count(1, "count_a"), Aggregate::count_rows("rows")})};
    require(plan.schema().column_count() == 3 && plan.schema().column(1).name == "count_a",
            "InStream output schema is incorrect");
    check_rows(execute(plan, context), {
        Row{{Value{1}, count(2), count(3)}},
        Row{{Value{2}, count(0), count(2)}},
        Row{{Value{3}, count(1), count(1)}},
        Row{{null_int(), count(1), count(2)}},
    });
    require(context.memory().used_bytes() == 0, "InStream leaked group storage");
}

void test_distinct_keeps_first_row() {
    ExecutionContext context{ExecutionOptions{65536, ".", 42, false}};
    const SortKey key{KeyColumn{0}, KeyColumn{1}};
    InStreamPlan plan{std::make_unique<SortPlan>(scan(sorted_input()), key), key, Grouping::distinct()};
    check_rows(execute(plan, context), {
        row(Value{1}, Value{5}, "p"), row(Value{1}, null_int(), "q"),
        row(Value{2}, null_int(), "s"), row(Value{3}, Value{8}, "u"),
        row(null_int(), Value{9}, "v"), row(null_int(), null_int(), "w"),
    });
}

void test_empty_single_and_constant_input() {
    ExecutionContext context{ExecutionOptions{65536, ".", 42, false}};
    const auto grouping = Grouping::aggregate({Aggregate::count_rows("rows")});
    InStreamPlan empty{scan({}), SortKey{KeyColumn{0}}, grouping};
    require(execute(empty, context).empty(), "empty input must produce no groups");
    InStreamPlan single{scan({row(Value{4}, Value{1}, "x")}), SortKey{KeyColumn{0}}, grouping};
    check_rows(execute(single, context), {Row{{Value{4}, count(1)}}});
    std::vector<Row> constant;
    for (int i = 0; i < 50; i++) {
        constant.push_back(row(Value{6}, Value{i}, "c"));
    }
    InStreamPlan same{scan(std::move(constant)), SortKey{KeyColumn{0}}, grouping};
    check_rows(execute(same, context), {Row{{Value{6}, count(50)}}});
    InStreamPlan global{scan(sorted_input()), SortKey{}, grouping};
    check_rows(execute(global, context), {Row{{count(8)}}});
}

void test_compound_descending_key_after_sort() {
    ExecutionContext context{ExecutionOptions{65536, ".", 42, false}};
    const SortKey key{KeyColumn{0, SortDirection::Descending, NullOrder::First},
                      KeyColumn{1, SortDirection::Ascending}};
    std::vector<Row> input{row(Value{1}, Value{2}, "a"), row(Value{2}, Value{1}, "b"), row(null_int(), Value{1}, "c"),
                           row(Value{1}, Value{2}, "d"), row(Value{2}, Value{1}, "e"), row(Value{1}, Value{3}, "f")};
    auto sort = std::make_unique<SortPlan>(scan(std::move(input)), key);
    InStreamPlan plan{std::move(sort), key, Grouping::aggregate({Aggregate::count_rows("rows"),
                                                                 Aggregate::max(2, "last_tag")})};
    check_rows(execute(plan, context), {
        Row{{null_int(), Value{1}, count(1), Value{"c"}}},
        Row{{Value{2}, Value{1}, count(2), Value{"e"}}},
        Row{{Value{1}, Value{2}, count(2), Value{"d"}}},
        Row{{Value{1}, Value{3}, count(1), Value{"f"}}},
    });
}

void test_unsorted_input_is_rejected() {
    ExecutionContext context{ExecutionOptions{65536, ".", 42, false}};
    InStreamPlan plan{scan({row(Value{2}, Value{1}, "x"), row(Value{1}, Value{1}, "y")}), SortKey{KeyColumn{0}},
                      Grouping::distinct()};
    require_throws<std::logic_error>([&] { (void)execute(plan, context); }, "unsorted input was accepted");
    require(context.memory().used_bytes() == 0, "rejected input leaked memory");
}

// After a failure the iterator must refuse to continue until it is closed, rather than emit rows from partial state.
void require_closed_after_failure(Iterator& iterator, const char* message) {
    Row row;
    try {
        (void)iterator.next(row);
        throw std::runtime_error("a further next() succeeded after a failure");
    } catch (const std::logic_error& error) {
        require(std::string{error.what()}.find("must be closed") != std::string::npos, message);
    }
}

void test_failure_requires_close() {
    ExecutionContext context{ExecutionOptions{65536, ".", 42, false}};
    InStreamPlan plan{scan({row(Value{2}, Value{1}, "x"), row(Value{1}, Value{1}, "y"), row(Value{3}, Value{1}, "z")}),
                      SortKey{KeyColumn{0}}, Grouping::distinct()};
    auto iterator = plan.make_iterator(context);
    for (int pass = 0; pass < 2; pass++) {
        iterator->open();
        Row row;
        require_throws<std::logic_error>([&] { (void)iterator->next(row); }, "unsorted input was accepted");
        require_closed_after_failure(*iterator, "InStream continued after a failure");
        iterator->close();
    }
    require(context.memory().used_bytes() == 0, "failed InStream leaked memory");
}

void test_lifecycle_and_validation() {
    require_throws<std::invalid_argument>([] {
        InStreamPlan plan{nullptr, SortKey{KeyColumn{0}}, Grouping::distinct()};
    }, "null child accepted");
    require_throws<std::invalid_argument>([] {
        InStreamPlan plan{scan({}), SortKey{KeyColumn{5}}, Grouping::distinct()};
    }, "out-of-range key accepted");

    ExecutionContext context{ExecutionOptions{65536, ".", 42, false}};
    auto iterator = [&] {
        InStreamPlan plan{scan(sorted_input()), SortKey{KeyColumn{0}}, Grouping::aggregate({Aggregate::count_rows("n")})};
        return plan.make_iterator(context);
    }();
    Row output;
    require_throws<std::logic_error>([&] { (void)iterator->next(output); }, "next before open succeeded");
    for (int pass = 0; pass < 2; pass++) {
        iterator->open();
        require_throws<std::logic_error>([&] { iterator->open(); }, "double open succeeded");
        require(iterator->next(output) && std::get<std::int64_t>(output.value(1).storage()) == 3,
                "first group is incorrect");
        // Closing mid-group must discard the pending group so the next pass starts clean.
        iterator->close();
    }
    iterator->open();
    int groups = 0;
    while (iterator->next(output)) {
        groups++;
    }
    require(groups == 4 && !iterator->next(output), "full pass after early closes is incorrect");
    iterator->close();
    output = Row{};
    require(context.memory().used_bytes() == 0, "InStream leaked memory across passes");
}
}

int main() {
    return rqe::test::run_tests({
        {"grouped count with NULLs", test_grouped_count_with_nulls},
        {"distinct keeps first row", test_distinct_keeps_first_row},
        {"empty, single and constant input", test_empty_single_and_constant_input},
        {"compound descending key after sort", test_compound_descending_key_after_sort},
        {"unsorted input is rejected", test_unsorted_input_is_rejected},
        {"failure requires close", test_failure_requires_close},
        {"lifecycle and validation", test_lifecycle_and_validation},
    });
}
