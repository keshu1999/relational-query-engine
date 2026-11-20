#include "rqe/operator/in_stream.hpp"
#include "rqe/operator/scan.hpp"
#include "rqe/operator/sort.hpp"
#include "rqe/execution/execution_context.hpp"
#include "common/file_helpers.hpp"
#include "common/execution_helpers.hpp"
#include "common/test_helpers.hpp"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
using namespace rqe;
using rqe::test::check_row;
using rqe::test::require;
using rqe::test::require_closed_after_failure;

// (b INT64 nullable, a INT64 nullable, payload STRING)
Schema make_schema() {
    return Schema{{{"b", DataType::Int64, true}, {"a", DataType::Int64, true}, {"payload", DataType::String}}};
}

struct InputRow {
    std::optional<std::int64_t> b;
    std::optional<std::int64_t> a;
    std::string payload;
};

Value nullable(const std::optional<std::int64_t>& value) {
    return value ? Value{*value} : Value::null(DataType::Int64);
}

// Every 17th key and every 5th A is NULL, and one extra group holds only NULL A values.
std::vector<InputRow> make_input(int count, int groups, std::size_t payload_bytes) {
    std::vector<InputRow> input;
    for (int i = 0; i < count; i++) {
        InputRow row;
        if (i % 17 != 0) {
            row.b = (static_cast<std::int64_t>(i) * 7919) % groups;
        }
        if (i % 5 != 0) {
            row.a = (static_cast<std::int64_t>(i) * 31) % 1000;
        }
        row.payload = std::string(payload_bytes, static_cast<char>('a' + i % 26)) + std::to_string(i);
        input.push_back(std::move(row));
    }
    for (int i = 0; i < 3; i++) {
        input.push_back({groups + 1, std::nullopt, "all-null-" + std::to_string(i)});
    }
    return input;
}

std::unique_ptr<Plan> scan(const std::vector<InputRow>& input) {
    std::vector<Row> rows;
    for (const auto& row : input) {
        rows.push_back(Row{{nullable(row.b), nullable(row.a), Value{row.payload}}});
    }
    return std::make_unique<ScanPlan>(make_schema(), std::move(rows));
}

std::vector<Aggregate> all_aggregates() {
    return {Aggregate::count(1, "count_a"), Aggregate::count_rows("rows"), Aggregate::sum(1, "sum_a"),
            Aggregate::min(2, "min_payload"), Aggregate::max(2, "max_payload"), Aggregate::average(1, "avg_a")};
}

// Independent oracle: a map ordered like the ascending, NULLs-last key.
std::vector<Row> expected_groups(const std::vector<InputRow>& input) {
    struct Group {
        std::int64_t count_a = 0;
        std::int64_t rows = 0;
        std::int64_t sum_a = 0;
        std::string min_payload;
        std::string max_payload;
    };
    std::map<std::pair<bool, std::int64_t>, Group> groups;
    for (const auto& row : input) {
        auto& group = groups[{!row.b.has_value(), row.b.value_or(0)}];
        if (group.rows == 0 || row.payload < group.min_payload) {
            group.min_payload = row.payload;
        }
        if (group.rows == 0 || row.payload > group.max_payload) {
            group.max_payload = row.payload;
        }
        group.rows++;
        if (row.a) {
            group.count_a++;
            group.sum_a += *row.a;
        }
    }
    std::vector<Row> rows;
    for (const auto& [key, group] : groups) {
        const bool any_a = group.count_a > 0;
        rows.push_back(Row{{key.first ? Value::null(DataType::Int64) : Value{key.second},
                            Value{group.count_a}, Value{group.rows},
                            any_a ? Value{group.sum_a} : Value::null(DataType::Int64),
                            Value{group.min_payload}, Value{group.max_payload},
                            any_a ? Value{static_cast<double>(group.sum_a) / static_cast<double>(group.count_a)}
                                  : Value::null(DataType::Double)}});
    }
    return rows;
}

// Streams the result instead of collecting it, so the check itself stays out of the budget.
void require_streamed(Iterator& iterator, const std::vector<Row>& expected) {
    Row output;
    for (const auto& row : expected) {
        require(iterator.next(output), "in-sort result ended early");
        check_row(output, row);
    }
    require(!iterator.next(output) && !iterator.next(output), "in-sort result has extra rows");
}

void require_collapse_invariant(const SortMetrics& metrics) {
    require(metrics.input_rows == metrics.output_rows + metrics.collapsed_rows,
            "every input row must be emitted or absorbed exactly once");
}

void test_grouping_that_fits_never_spills() {
    // The input is about twenty times the budget, but its ten groups fit, so collapsing in memory avoids any spill.
    rqe::test::TemporaryDirectory directory;
    const auto input = make_input(3000, 8, 20);
    SortPlan plan{scan(input), SortKey{KeyColumn{0}}, Grouping::aggregate(all_aggregates())};
    require(plan.schema().column_count() == 7 && plan.schema().column(6).name == "avg_a",
            "in-sort grouping must expose the output schema");
    ExecutionContext context{ExecutionOptions{32768, directory.path(), 42, false}};
    auto iterator = plan.make_iterator(context);
    iterator->open();
    require(context.stats().bytes_written == 0, "a grouping whose result fits in memory spilled");
    require_streamed(*iterator, expected_groups(input));
    const auto& metrics = context.stats().sort_metrics.back();
    require(metrics.initial_runs.empty() && metrics.input_rows == input.size() && metrics.output_rows == 10,
            "in-memory grouping metrics are incorrect");
    require_collapse_invariant(metrics);
    require(context.memory().peak_bytes() <= 32768, "in-memory grouping exceeded its budget");
    iterator->close();
    require(context.memory().used_bytes() == 0, "in-memory grouping leaked memory");
}

// A grouping whose 99 groups fit keeps them in memory although its last row's key is 8 KiB, as without chaining.
// Reserving room for chaining's key copies once shifted when the batch collapsed, so that row forced a spill no final merge could read.
// These row counts fit without chaining at every temporary path length tried, and failed with the reservation at every one.
void test_grouping_with_a_late_wide_key_still_fits() {
    for (const auto& [count, sum] : {std::pair<std::int64_t, bool>{977, false}, {977, true}, {1173, false}, {1173, true}}) {
        Schema schema{{{"key", DataType::String}, {"id", DataType::Int64}}};
        std::vector<Row> rows;
        std::vector<std::pair<std::string, std::int64_t>> expected;
        for (std::int64_t i = 0; i < count; i++) {
            const std::int64_t value = (i / 97) % 2 ? i % 97 : 97 - i % 97;
            std::string key = std::to_string(100000 + value) + std::string(i == count - 1 ? 8186 : 34, 'x');
            expected.emplace_back(key, i);
            rows.push_back(Row{{Value{key}, Value{i}}});
        }
        std::stable_sort(expected.begin(), expected.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        std::vector<std::pair<std::string, std::int64_t>> groups;
        for (const auto& [key, id] : expected) {
            if (groups.empty() || groups.back().first != key) {
                groups.emplace_back(key, id);
            } else if (sum) {
                groups.back().second += id;
            }
        }
        rqe::test::TemporaryDirectory directory;
        SortPlan plan{std::make_unique<ScanPlan>(schema, std::move(rows)), SortKey{KeyColumn{0}},
                      sum ? Grouping::aggregate({Aggregate::sum(1, "sum")}) : Grouping::distinct()};
        ExecutionContext context{ExecutionOptions{65536, directory.path(), 42, false}};
        auto iterator = plan.make_iterator(context);
        iterator->open();
        require(context.stats().bytes_written == 0, "a grouping that fits spilled after a late wide key");
        Row output;
        for (const auto& [key, value] : groups) {
            require(iterator->next(output), "late wide key grouping ended early");
            const auto& stored = std::get<ValueString>(output.value(0).storage());
            require(std::string_view{stored.data(), stored.size()} == key &&
                    std::get<std::int64_t>(output.value(1).storage()) == value,
                    "late wide key grouping produced a wrong group");
        }
        require(!iterator->next(output), "late wide key grouping produced extra groups");
        require(context.memory().peak_bytes() <= 65536, "late wide key grouping exceeded its budget");
        iterator->close();
        output = Row{};
        require(context.memory().used_bytes() == 0, "late wide key grouping leaked memory");
    }
}

void test_grouping_spills_and_combines_partial_states() {
    rqe::test::TemporaryDirectory directory;
    const auto input = make_input(1500, 700, 40);
    SortPlan plan{scan(input), SortKey{KeyColumn{0}}, Grouping::aggregate(all_aggregates())};
    ExecutionContext context{ExecutionOptions{16384, directory.path(), 42, false}};
    auto iterator = plan.make_iterator(context);
    iterator->open();
    require_streamed(*iterator, expected_groups(input));
    const auto& metrics = context.stats().sort_metrics.back();
    require(metrics.initial_runs.size() >= 2 && !metrics.intermediate_merges.empty(),
            "many groups did not exercise spilling and intermediate merging");
    require(metrics.collapsed_rows > 0, "no rows were collapsed");
    require_collapse_invariant(metrics);
    require(context.memory().peak_bytes() <= 16384, "spilled grouping exceeded its budget");
    iterator->close();
    require(context.memory().used_bytes() == 0, "spilled grouping leaked memory");
    require(std::filesystem::is_empty(directory.path()), "spilled grouping left run files behind");
}

void test_distinct_keeps_first_occurrence_across_runs() {
    rqe::test::TemporaryDirectory directory;
    const auto input = make_input(1200, 400, 40);
    SortPlan plan{scan(input), SortKey{KeyColumn{0}}, Grouping::distinct()};
    ExecutionContext context{ExecutionOptions{16384, directory.path(), 42, false}};
    auto iterator = plan.make_iterator(context);
    iterator->open();

    std::map<std::pair<bool, std::int64_t>, const InputRow*> first;
    for (const auto& row : input) {
        first.try_emplace({!row.b.has_value(), row.b.value_or(0)}, &row);
    }
    std::vector<Row> expected;
    for (const auto& [key, row] : first) {
        expected.push_back(Row{{nullable(row->b), nullable(row->a), Value{row->payload}}});
    }
    require_streamed(*iterator, expected);
    const auto& metrics = context.stats().sort_metrics.back();
    require(metrics.initial_runs.size() >= 2, "distinct input did not spill");
    require_collapse_invariant(metrics);
    require(context.memory().peak_bytes() <= 16384, "in-sort distinct exceeded its budget");
    iterator->close();
    require(std::filesystem::is_empty(directory.path()), "in-sort distinct left run files behind");
}

// After a failure the iterator must refuse to continue until it is closed, rather than emit rows from partial state.
void test_final_merge_failure_requires_close() {
    // Key 500's two values are the first and last input rows, so they meet, and their SUM overflows, only while the final merge streams.
    rqe::test::TemporaryDirectory directory;
    Schema schema{{{"k", DataType::Int64}, {"v", DataType::Int64}}};
    std::vector<Row> rows{Row{{Value{500}, Value{std::numeric_limits<std::int64_t>::max()}}}};
    for (int i = 0; i < 2000; i++) {
        const int key = (i * 7) % 1000;
        rows.push_back(Row{{Value{key == 500 ? 501 : key}, Value{1}}});
    }
    rows.push_back(Row{{Value{500}, Value{1}}});
    SortPlan plan{std::make_unique<ScanPlan>(schema, std::move(rows)), SortKey{KeyColumn{0}},
                  Grouping::aggregate({Aggregate::sum(1, "s")})};
    ExecutionContext context{ExecutionOptions{16384, directory.path(), 42, false}};
    auto iterator = plan.make_iterator(context);
    iterator->open();
    require(context.stats().sort_metrics.back().initial_runs.size() >= 2, "overflow fixture did not spill");
    Row row;
    bool overflowed = false;
    try {
        while (iterator->next(row)) {
        }
    } catch (const std::overflow_error&) {
        overflowed = true;
    }
    require(overflowed, "SUM overflow in the final merge was not reported");
    require_closed_after_failure(*iterator, "Sort continued after a failure");
    iterator->close();
    row = Row{};
    require(context.memory().used_bytes() == 0, "failed sort leaked memory");
    require(std::filesystem::is_empty(directory.path()), "failed sort left run files behind");
}

// MIN and MAX skip NULLs that arrive before and after a group's values, in the sort, after spilling, and in InStream.
// A group whose values are all NULL gives NULL for both.
void test_min_and_max_skip_nulls_within_a_group() {
    std::vector<InputRow> input;
    for (int i = 0; i < 3000; i++) {
        const std::int64_t group = i % 3;
        const bool null_a = group == 2 || i % 4 == 1;
        input.push_back({group, null_a ? std::nullopt : std::optional<std::int64_t>{(i * 37) % 500}, "p" + std::to_string(i)});
    }
    std::map<std::int64_t, std::pair<std::int64_t, std::int64_t>> extremes;
    for (const auto& row : input) {
        if (row.a) {
            const auto found = extremes.find(*row.b);
            if (found == extremes.end()) {
                extremes[*row.b] = {*row.a, *row.a};
            } else {
                found->second = {std::min(found->second.first, *row.a), std::max(found->second.second, *row.a)};
            }
        }
    }
    std::vector<Row> expected;
    for (std::int64_t group = 0; group < 3; group++) {
        const auto found = extremes.find(group);
        expected.push_back(Row{{Value{group},
                                found == extremes.end() ? Value::null(DataType::Int64) : Value{found->second.first},
                                found == extremes.end() ? Value::null(DataType::Int64) : Value{found->second.second}}});
    }
    const SortKey key{KeyColumn{0}};
    const Grouping grouping = Grouping::aggregate({Aggregate::min(1, "min_a"), Aggregate::max(1, "max_a")});
    for (const std::size_t budget : {std::size_t{1 << 20}, std::size_t{16384}}) {
        rqe::test::TemporaryDirectory directory;
        ExecutionContext context{ExecutionOptions{budget, directory.path(), 42, false}};
        SortPlan in_sort{scan(input), key, grouping};
        InStreamPlan in_stream{std::make_unique<SortPlan>(scan(input), key), key, grouping};
        for (const Plan* plan : {static_cast<const Plan*>(&in_sort), static_cast<const Plan*>(&in_stream)}) {
            auto iterator = plan->make_iterator(context);
            iterator->open();
            require_streamed(*iterator, expected);
            iterator->close();
        }
        require(context.memory().used_bytes() == 0 && std::filesystem::is_empty(directory.path()),
                "MIN and MAX over NULLs leaked memory or run files");
    }
}

void test_full_row_distinct_empty_input_and_reopen() {
    ExecutionContext context{ExecutionOptions{65536, ".", 42, false}};
    const SortKey all_columns{KeyColumn{0}, KeyColumn{1}, KeyColumn{2}};
    std::vector<InputRow> input{{2, 1, "x"}, {1, std::nullopt, "y"}, {2, 1, "x"}, {1, std::nullopt, "y"}, {2, 1, "z"}};
    SortPlan plan{scan(input), all_columns, Grouping::distinct()};
    auto iterator = plan.make_iterator(context);
    for (int pass = 0; pass < 2; pass++) {
        iterator->open();
        require_streamed(*iterator, {Row{{Value{1}, Value::null(DataType::Int64), Value{"y"}}},
                                     Row{{Value{2}, Value{1}, Value{"x"}}}, Row{{Value{2}, Value{1}, Value{"z"}}}});
        iterator->close();
    }
    require(context.stats().sort_metrics.size() == 2, "each pass must register its own metrics");

    SortPlan empty{scan({}), SortKey{KeyColumn{0}}, Grouping::aggregate({Aggregate::count_rows("rows")})};
    iterator = empty.make_iterator(context);
    iterator->open();
    Row output;
    require(!iterator->next(output), "empty grouped input must produce no groups");
    iterator->close();
    require(context.memory().used_bytes() == 0, "in-sort distinct leaked memory");
}
}

int main() {
    return rqe::test::run_tests({
        {"grouping that fits never spills", test_grouping_that_fits_never_spills},
        {"grouping with a late wide key still fits", test_grouping_with_a_late_wide_key_still_fits},
        {"grouping spills and combines partial states", test_grouping_spills_and_combines_partial_states},
        {"distinct keeps first occurrence across runs", test_distinct_keeps_first_occurrence_across_runs},
        {"final merge failure requires close", test_final_merge_failure_requires_close},
        {"MIN and MAX skip NULLs within a group", test_min_and_max_skip_nulls_within_a_group},
        {"full-row distinct, empty input and reopen", test_full_row_distinct_empty_input_and_reopen},
    });
}
