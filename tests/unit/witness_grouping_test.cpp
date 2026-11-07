#include "rqe/operator/in_stream.hpp"
#include "rqe/operator/scan.hpp"
#include "rqe/operator/sort.hpp"
#include "rqe/operator/witness.hpp"
#include "rqe/execution/execution_context.hpp"
#include "common/tamper_plan.hpp"
#include "common/test_helpers.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {
using namespace rqe;
using rqe::test::Corruption;
using rqe::test::TamperPlan;
using rqe::test::drain;
using rqe::test::require;
using rqe::test::require_detected;
using rqe::test::require_throws;

// (b INT64 nullable, a INT64 nullable, tag STRING)
Schema make_schema() {
    return Schema{{{"b", DataType::Int64, true}, {"a", DataType::Int64, true}, {"tag", DataType::String}}};
}

std::vector<Row> make_rows(int count) {
    std::vector<Row> rows;
    for (int i = 0; i < count; i++) {
        rows.push_back(Row{{i % 11 == 0 ? Value::null(DataType::Int64) : Value{(i * 13) % 40},
                            i % 4 == 0 ? Value::null(DataType::Int64) : Value{(i * 7) % 9},
                            Value{"tag-" + std::to_string(i % 23)}}});
    }
    return rows;
}

std::unique_ptr<Plan> scan(int count) {
    return std::make_unique<ScanPlan>(make_schema(), make_rows(count));
}

std::vector<Aggregate> aggregates() {
    return {Aggregate::count(1, "count_a"), Aggregate::count_rows("rows"), Aggregate::sum(1, "sum_a"),
            Aggregate::min(2, "min_tag"), Aggregate::max(2, "max_tag"), Aggregate::average(1, "avg_a")};
}

// Scan, input witness, in-sort grouping, optional tamper, then the grouping output witness.
std::unique_ptr<Plan> witnessed_sort_grouping(int rows, std::optional<TamperPlan::Action> action = std::nullopt,
                                              std::size_t row = 0, std::size_t column = 0,
                                              std::optional<Value> value = std::nullopt,
                                              std::size_t filter_bits = std::size_t{1} << 15) {
    auto state = std::make_shared<WitnessState>();
    const SortKey key{KeyColumn{0}};
    auto input = std::make_unique<WitnessPlan>(scan(rows), state, WitnessRole::Input);
    std::unique_ptr<Plan> plan = std::make_unique<SortPlan>(std::move(input), key, Grouping::aggregate(aggregates()));
    if (action) {
        plan = std::make_unique<TamperPlan>(std::move(plan), *action, row, column, std::move(value));
    }
    auto check = WitnessCheck::grouping(key, aggregates());
    check.filter_bits = filter_bits;
    return std::make_unique<WitnessPlan>(std::move(plan), state, std::move(check));
}

// Scan, sort, input witness, in-stream distinct on (b, a), optional tamper, then the distinct output witness.
std::unique_ptr<Plan> witnessed_stream_distinct(std::optional<TamperPlan::Action> action = std::nullopt,
                                                std::size_t row = 0, std::size_t column = 0,
                                                std::optional<Value> value = std::nullopt) {
    auto state = std::make_shared<WitnessState>();
    const SortKey key{KeyColumn{0}, KeyColumn{1}};
    auto sorted = std::make_unique<SortPlan>(scan(300), key);
    auto input = std::make_unique<WitnessPlan>(std::move(sorted), state, WitnessRole::Input);
    std::unique_ptr<Plan> plan = std::make_unique<InStreamPlan>(std::move(input), key, Grouping::distinct("rows"));
    if (action) {
        plan = std::make_unique<TamperPlan>(std::move(plan), *action, row, column, std::move(value));
    }
    return std::make_unique<WitnessPlan>(std::move(plan), state, WitnessCheck::distinct(key));
}

// Witnesses an InStream over already sorted rows with the counts with_witness_counts adds, tampering with one output row.
std::unique_ptr<Plan> witnessed_counted(const Schema& schema, std::vector<Row> rows, const Grouping& requested,
                                        std::optional<TamperPlan::Action> action = std::nullopt, std::size_t row = 0,
                                        std::size_t column = 0, std::optional<Value> value = std::nullopt) {
    auto state = std::make_shared<WitnessState>();
    const SortKey key{KeyColumn{0}};
    const Grouping grouping = with_witness_counts(schema, requested);
    auto input = std::make_unique<WitnessPlan>(std::make_unique<ScanPlan>(schema, std::move(rows)), state,
                                               WitnessRole::Input);
    std::unique_ptr<Plan> plan = std::make_unique<InStreamPlan>(std::move(input), key, grouping);
    if (action) {
        plan = std::make_unique<TamperPlan>(std::move(plan), *action, row, column, std::move(value));
    }
    return std::make_unique<WitnessPlan>(std::move(plan), state,
        grouping.mode == Grouping::Mode::Distinct ? WitnessCheck::distinct(key)
                                                  : WitnessCheck::grouping(key, grouping.aggregates));
}

// Ascending distinct keys, enough to fill the default 32,768-bit filters many times over.
std::vector<Row> many_keys(int count) {
    std::vector<Row> rows;
    for (int i = 0; i < count; i++) {
        rows.push_back(Row{{Value{i}, Value{i}}});
    }
    return rows;
}

void test_correct_results_pass() {
    // A 16 KiB budget makes the in-sort grouping spill and merge, and the smaller witness filters are charged to the same budget.
    ExecutionContext spilling{ExecutionOptions{16384, ".", 42, false}};
    const auto groups = drain(*witnessed_sort_grouping(2000, std::nullopt, 0, 0, std::nullopt, 1024), spilling);
    require(groups == 41 && spilling.stats().bytes_written > 0,
            "spilled grouping produced the wrong number of groups or did not spill");
    ExecutionContext context{ExecutionOptions{65536, ".", 42, false}};
    require(drain(*witnessed_stream_distinct(), context) > 40, "in-stream distinct removed too much");

    auto state = std::make_shared<WitnessState>();
    const SortKey key{KeyColumn{0}};
    auto input = std::make_unique<WitnessPlan>(std::make_unique<SortPlan>(scan(500), key), state, WitnessRole::Input);
    WitnessPlan output{std::make_unique<InStreamPlan>(std::move(input), key, Grouping::aggregate(aggregates())), state,
                       WitnessCheck::grouping(key, aggregates())};
    (void)drain(output, context);

    auto distinct_state = std::make_shared<WitnessState>();
    auto distinct_input = std::make_unique<WitnessPlan>(scan(500), distinct_state, WitnessRole::Input);
    WitnessPlan distinct{std::make_unique<SortPlan>(std::move(distinct_input), key, Grouping::distinct("rows")),
                         distinct_state, WitnessCheck::distinct(key)};
    require(drain(distinct, context) == 41, "in-sort distinct produced the wrong number of keys");
    require(context.memory().used_bytes() == 0 && spilling.memory().used_bytes() == 0,
            "witness filters were not released");
}

void test_grouping_corruptions_are_detected() {
    using Action = TamperPlan::Action;
    const std::vector<Corruption> cases{
        {Action::Drop, 5, 0, std::nullopt, "key sets differ"},
        {Action::Duplicate, 5, 0, std::nullopt, "repeated key"},
        {Action::Swap, 5, 0, std::nullopt, "out-of-order"},
        {Action::Replace, 5, 1, Value{std::int64_t{999}}, "aggregate values"},
        {Action::Replace, 5, 2, Value{std::int64_t{1}}, "aggregate values"},
        {Action::Replace, 5, 3, Value{std::int64_t{-1}}, "aggregate values"},
        {Action::Replace, 5, 4, Value{"tag-0-forged"}, "MIN or MAX"},
        {Action::Replace, 5, 5, Value{"tag-9"}, "MIN or MAX"},
    };
    for (const auto& item : cases) {
        ExecutionContext context{ExecutionOptions{65536, ".", 42, false}};
        require_detected(*witnessed_sort_grouping(600, item.action, item.row, item.column, item.value), context,
                         item.reason);
        require(context.memory().used_bytes() == 0, "failed verification leaked witness memory");
    }
}

void test_distinct_corruptions_are_detected() {
    using Action = TamperPlan::Action;
    const std::vector<Corruption> cases{
        {Action::Drop, 7, 0, std::nullopt, "key sets differ"},
        {Action::Duplicate, 7, 0, std::nullopt, "repeated key"},
        {Action::Replace, 7, 2, Value{"forged"}, "does not occur in the input"},
    };
    for (const auto& item : cases) {
        ExecutionContext context{ExecutionOptions{65536, ".", 42, false}};
        require_detected(*witnessed_stream_distinct(item.action, item.row, item.column, item.value), context,
                         item.reason);
    }
}

void test_counts_catch_errors_at_any_cardinality() {
    // Filters full of 100,000 keys cannot see one key go missing, but the reconciled row counts can.
    using Action = TamperPlan::Action;
    const Schema schema{{{"k", DataType::Int64}, {"v", DataType::Int64}}};
    ExecutionContext context{ExecutionOptions{1 << 20, ".", 42, false}};
    require(drain(*witnessed_counted(schema, many_keys(100000), Grouping::distinct()), context) == 100000,
            "a correct high-cardinality distinct was rejected");
    require_detected(*witnessed_counted(schema, many_keys(100000), Grouping::distinct(), Action::Drop, 50000),
                     context, "distinct row counts");
    require_detected(*witnessed_counted(schema, many_keys(1000), Grouping::distinct(), Action::Replace, 10, 2,
                                        Value{std::int64_t{2}}), context, "distinct row counts");
    require_detected(*witnessed_counted(schema, many_keys(1000), Grouping::distinct(), Action::Replace, 10, 2,
                                        Value{std::int64_t{0}}), context, "not positive");
    const auto min_only = Grouping::aggregate({Aggregate::min(1, "min_v")});
    require(drain(*witnessed_counted(schema, many_keys(100000), min_only), context) == 100000,
            "a correct high-cardinality MIN grouping was rejected");
    require_detected(*witnessed_counted(schema, many_keys(100000), min_only, Action::Drop, 50000), context,
                     "aggregate values");
    require(context.memory().used_bytes() == 0, "count checks leaked witness memory");
}

void test_null_aggregates_are_verified() {
    // One group holds 5 and -5, whose SUM is 0, and another holds only NULLs, whose SUM, MIN and MAX are NULL.
    using Action = TamperPlan::Action;
    const Schema schema{{{"k", DataType::Int64}, {"v", DataType::Int64, true}}};
    const auto rows = [] {
        return std::vector<Row>{Row{{Value{1}, Value{5}}}, Row{{Value{1}, Value{-5}}},
                                Row{{Value{2}, Value::null(DataType::Int64)}},
                                Row{{Value{2}, Value::null(DataType::Int64)}}};
    };
    const auto null = Value::null(DataType::Int64);
    ExecutionContext context{ExecutionOptions{65536, ".", 42, false}};
    for (const auto& aggregate : {Aggregate::sum(1, "a"), Aggregate::min(1, "a"), Aggregate::max(1, "a")}) {
        const auto grouping = Grouping::aggregate({aggregate});
        require(drain(*witnessed_counted(schema, rows(), grouping), context) == 2, "correct NULL aggregates were rejected");
        require_detected(*witnessed_counted(schema, rows(), grouping, Action::Replace, 0, 1, null), context,
                         "NULL when its group has values");
        require_detected(*witnessed_counted(schema, rows(), grouping, Action::Replace, 1, 1, Value{std::int64_t{0}}),
                         context, "not NULL when it has none");
    }
    require(context.memory().used_bytes() == 0, "NULL checks leaked witness memory");
}

void test_check_validation() {
    auto state = std::make_shared<WitnessState>();
    require_throws<std::invalid_argument>([&] {
        WitnessPlan plan{scan(1), state, WitnessCheck::grouping(SortKey{KeyColumn{0}}, aggregates())};
    }, "grouping check over a non-grouped schema accepted");
    require_throws<std::invalid_argument>([&] {
        auto check = WitnessCheck::distinct(SortKey{KeyColumn{0}});
        check.filter_bits = 100;
        WitnessPlan plan{scan(1), state, std::move(check)};
    }, "non-power-of-two filter accepted");
    require_throws<std::invalid_argument>([&] {
        WitnessPlan plan{scan(1), state, WitnessCheck::distinct(SortKey{KeyColumn{3}})};
    }, "out-of-range distinct key accepted");
    const SortKey key{KeyColumn{0}};
    require_throws<std::invalid_argument>([&] {
        WitnessPlan plan{std::make_unique<SortPlan>(scan(1), key, Grouping::distinct()), state, WitnessCheck::distinct(key)};
    }, "a distinct witness without row counts accepted");
    const std::vector<Aggregate> no_rows{Aggregate::count(1, "c"), Aggregate::max(2, "m")};
    require_throws<std::invalid_argument>([&] {
        WitnessPlan plan{std::make_unique<SortPlan>(scan(1), key, Grouping::aggregate(no_rows)), state,
                         WitnessCheck::grouping(key, no_rows)};
    }, "a grouping witness without COUNT(*) accepted");
    const std::vector<Aggregate> unpaired{Aggregate::count_rows("n"), Aggregate::sum(1, "s")};
    require_throws<std::invalid_argument>([&] {
        WitnessPlan plan{std::make_unique<SortPlan>(scan(1), key, Grouping::aggregate(unpaired)), state,
                         WitnessCheck::grouping(key, unpaired)};
    }, "a nullable SUM without its COUNT accepted");
    const auto counted = with_witness_counts(make_schema(), Grouping::aggregate(unpaired));
    require(counted.aggregates.size() == 3 && counted.aggregates[2].function == AggregateFunction::Count &&
            counted.aggregates[2].column == 1, "with_witness_counts did not pair the nullable SUM");
}
}

int main() {
    return rqe::test::run_tests({
        {"correct results pass", test_correct_results_pass},
        {"grouping corruptions are detected", test_grouping_corruptions_are_detected},
        {"distinct corruptions are detected", test_distinct_corruptions_are_detected},
        {"counts catch errors at any cardinality", test_counts_catch_errors_at_any_cardinality},
        {"NULL aggregates are verified", test_null_aggregates_are_verified},
        {"check validation", test_check_validation},
    });
}
