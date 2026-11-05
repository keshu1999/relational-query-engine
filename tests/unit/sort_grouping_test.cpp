#include "rqe/operator/scan.hpp"
#include "rqe/operator/sort.hpp"
#include "rqe/execution/execution_context.hpp"
#include "common/file_helpers.hpp"
#include "common/test_helpers.hpp"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace {
using namespace rqe;
using rqe::test::check_row;
using rqe::test::require;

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
        {"grouping spills and combines partial states", test_grouping_spills_and_combines_partial_states},
        {"distinct keeps first occurrence across runs", test_distinct_keeps_first_occurrence_across_runs},
        {"full-row distinct, empty input and reopen", test_full_row_distinct_empty_input_and_reopen},
    });
}
