#include "rqe/operator/in_stream.hpp"
#include "rqe/operator/scan.hpp"
#include "rqe/operator/sort.hpp"
#include "rqe/operator/witness.hpp"
#include "rqe/execution/execution_context.hpp"
#include "common/file_helpers.hpp"
#include "common/tamper_plan.hpp"
#include "common/test_helpers.hpp"

#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {
using namespace rqe;
using rqe::test::Corruption;
using rqe::test::RewritePlan;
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
    rqe::test::TemporaryDirectory directory;
    ExecutionContext spilling{ExecutionOptions{16384, directory.path(), 42, false}};
    const auto groups = drain(*witnessed_sort_grouping(2000, std::nullopt, 0, 0, std::nullopt, 1024), spilling);
    require(groups == 41 && spilling.stats().bytes_written > 0,
            "spilled grouping produced the wrong number of groups or did not spill");
    require(std::filesystem::is_empty(directory.path()), "spilled grouping left run files behind");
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
        {Action::Replace, 5, 1, Value{std::int64_t{999}}, "outside the range"},
        {Action::Replace, 5, 2, Value{std::int64_t{999}}, "aggregate values"},
        {Action::Replace, 5, 2, Value{std::int64_t{0}}, "outside the range"},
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

// Twenty groups of three rows with positive and negative values, grouped in a sort with the witness counts, rewriting chosen output rows.
std::unique_ptr<Plan> rewritten_grouping(const std::vector<Aggregate>& requested, RewritePlan::Rewrite rewrite) {
    const Schema schema{{{"k", DataType::Int64}, {"v", DataType::Int64}}};
    std::vector<Row> rows;
    for (int group = 0; group < 20; group++) {
        for (int i = 0; i < 3; i++) {
            rows.push_back(Row{{Value{group * 7919 % 1000003}, Value{(group % 2 == 0 ? 1 : -1) * (group * 31 + i)}}});
        }
    }
    auto state = std::make_shared<WitnessState>();
    const SortKey key{KeyColumn{0}};
    const Grouping grouping = with_witness_counts(schema, Grouping::aggregate(requested));
    auto input = std::make_unique<WitnessPlan>(std::make_unique<ScanPlan>(schema, std::move(rows)), state, WitnessRole::Input);
    auto plan = std::make_unique<RewritePlan>(std::make_unique<SortPlan>(std::move(input), key, grouping), std::move(rewrite));
    return std::make_unique<WitnessPlan>(std::move(plan), state, WitnessCheck::grouping(key, grouping.aggregates));
}

void test_high_bit_errors_are_detected() {
    // Modulo 2^64 an error of 2^63 in two groups cancels for about half of all key pairs.
    // These all passed before sums were also kept exactly and modulo a prime.
    ExecutionContext context{ExecutionOptions{1 << 20, ".", 42, false}};
    const std::int64_t sign = std::numeric_limits<std::int64_t>::min();
    // A count with its sign bit flipped is negative, which the range check catches before the sums are compared.
    const std::vector<std::pair<Aggregate, const char*>> cases{{Aggregate::sum(1, "s"), "aggregate values"},
                                                               {Aggregate::count_rows("n"), "COUNT is outside"},
                                                               {Aggregate::count(1, "c"), "COUNT is outside"}};
    for (const auto& [aggregate, reason] : cases) {
        require(drain(*rewritten_grouping({aggregate}, [](std::size_t, Row&) {}), context) == 20,
                "a correct grouping was rejected");
        for (std::size_t a = 0; a < 20; a++) {
            for (std::size_t b = a + 1; b < 20; b++) {
                const auto flip = [=](std::size_t index, Row& row) {
                    if (index == a || index == b) {
                        row.set_value(1, Value{std::get<std::int64_t>(row.value(1).storage()) ^ sign});
                    }
                };
                require_detected(*rewritten_grouping({aggregate}, flip), context, reason);
            }
        }
    }
    // Both counts of one replaced by INT64_MIN + 1, and both zero sums by INT64_MIN.
    const auto replace_all = [](std::int64_t value) {
        return [=](std::size_t, Row& row) { row.set_value(1, Value{value}); };
    };
    for (int second = 1; second < 12; second++) {
        const Schema schema{{{"k", DataType::Int64}, {"v", DataType::Int64}}};
        for (const bool sum : {false, true}) {
            auto state = std::make_shared<WitnessState>();
            const SortKey key{KeyColumn{0}};
            const auto aggregate = sum ? Aggregate::sum(1, "s") : Aggregate::count_rows("n");
            const Grouping grouping = with_witness_counts(schema, Grouping::aggregate({aggregate}));
            auto input = std::make_unique<WitnessPlan>(
                std::make_unique<ScanPlan>(schema, std::vector<Row>{Row{{Value{0}, Value{0}}}, Row{{Value{second}, Value{0}}}}), state,
                WitnessRole::Input);
            auto plan = std::make_unique<RewritePlan>(std::make_unique<InStreamPlan>(std::move(input), key, grouping),
                                                      replace_all(sum ? sign : sign + 1));
            WitnessPlan output{std::move(plan), state, WitnessCheck::grouping(key, grouping.aggregates)};
            // A forged count also leaves the range its group allows, which the witness checks first.
            require_detected(output, context, sum ? "aggregate values" : "COUNT is outside");
        }
    }
    require(context.memory().used_bytes() == 0, "rejected groupings leaked witness memory");
}

// (k INT64, v DOUBLE nullable, s STRING), sorted on k, with values whose double sum depends on addition order, NULLs, NaN and signed zeros.
std::vector<Row> streamed_rows() {
    const double nan = std::numeric_limits<double>::quiet_NaN();
    const auto null = Value::null(DataType::Double);
    return {Row{{Value{1}, Value{1e16}, Value{"m"}}}, Row{{Value{1}, Value{1.0}, Value{"a"}}},
            Row{{Value{1}, Value{-1e16}, Value{"z"}}}, Row{{Value{2}, null, Value{"q"}}},
            Row{{Value{2}, Value{-0.0}, Value{"b"}}}, Row{{Value{2}, Value{nan}, Value{"c"}}},
            Row{{Value{3}, null, Value{"x"}}}, Row{{Value{3}, null, Value{"y"}}},
            Row{{Value{4}, Value{-0.0}, Value{"k"}}}, Row{{Value{4}, Value{0.0}, Value{"j"}}}};
}

// A streamed witness around InStream or, to show it refuses, Sort, with one output row rewritten.
std::unique_ptr<Plan> streamed_plan(const Grouping& requested, bool in_stream, RewritePlan::Rewrite rewrite) {
    const Schema schema{{{"k", DataType::Int64}, {"v", DataType::Double, true}, {"s", DataType::String}}};
    auto state = std::make_shared<WitnessState>();
    const SortKey key{KeyColumn{0}};
    const Grouping grouping = with_witness_counts(schema, requested);
    auto input = std::make_unique<WitnessPlan>(std::make_unique<ScanPlan>(schema, streamed_rows()), state, WitnessRole::Input);
    std::unique_ptr<Plan> plan;
    if (in_stream) {
        plan = std::make_unique<InStreamPlan>(std::move(input), key, grouping);
    } else {
        plan = std::make_unique<SortPlan>(std::move(input), key, grouping);
    }
    plan = std::make_unique<RewritePlan>(std::move(plan), std::move(rewrite));
    auto check = grouping.mode == Grouping::Mode::Distinct ? WitnessCheck::distinct(key)
                                                           : WitnessCheck::grouping(key, grouping.aggregates);
    check.streamed = true;
    return std::make_unique<WitnessPlan>(std::move(plan), state, std::move(check));
}

void test_streamed_groups_are_checked_exactly() {
    // Each forgery below keeps every count and puts a value that occurs in the group, so only the exact per-group check can see it.
    const auto aggregates = Grouping::aggregate({Aggregate::sum(1, "sum"), Aggregate::average(1, "avg"), Aggregate::min(1, "min_v"),
                                                 Aggregate::max(2, "max_s"), Aggregate::min(2, "min_s")});
    const auto set = [](std::size_t target, std::size_t column, Value value) {
        return [=](std::size_t index, Row& row) {
            if (index == target) {
                row.set_value(column, value);
            }
        };
    };
    ExecutionContext context{ExecutionOptions{65536, ".", 42, false}};
    require(drain(*streamed_plan(aggregates, true, [](std::size_t, Row&) {}), context) == 4,
            "a correct streamed grouping with NULLs, NaN and signed zeros was rejected");
    require(drain(*streamed_plan(Grouping::distinct(), true, [](std::size_t, Row&) {}), context) == 4,
            "a correct streamed distinct was rejected");
    const std::vector<std::pair<RewritePlan::Rewrite, const char*>> cases{
        // In input order 1e16 + 1 rounds back to 1e16, so the true sum is 0, and summing in another order gives 1.
        {set(0, 1, Value{1.0}), "SUM or AVG"},
        {set(0, 2, Value{std::nextafter(0.0, 1.0)}), "SUM or AVG"},
        {set(0, 3, Value{1.0}), "MIN or MAX"},
        {set(0, 4, Value{"m"}), "MIN or MAX"},
        {set(3, 3, Value{0.0}), "MIN or MAX"},
        {set(3, 1, Value{-0.0}), "SUM or AVG"},
    };
    for (const auto& [rewrite, reason] : cases) {
        require_detected(*streamed_plan(aggregates, true, rewrite), context, reason);
    }
    // Distinct keeps each key's first row, so another row of the same group is wrong even though it occurs in the input.
    const auto second_row = [](std::size_t index, Row& row) {
        if (index == 0) {
            row.set_value(1, Value{1.0});
            row.set_value(2, Value{"a"});
        }
    };
    require_detected(*streamed_plan(Grouping::distinct(), true, second_row), context, "first row");
    // A sort reads all its input before emitting, so a streamed witness above it sees groups held after their input ended.
    require_detected(*streamed_plan(aggregates, false, [](std::size_t, Row&) {}), context, "held a finished group");
    require(context.memory().used_bytes() == 0, "streamed witness state leaked memory");
}

void test_streamed_nan_sums_match_any_payload() {
    // A NaN sum's payload depends on which operand the hardware keeps, and an optimizing compiler may swap them, so two NaN payloads must count as equal.
    // Finite values, signed zeros and NaN against a number still have to match exactly.
    const Schema schema{{{"k", DataType::Int64}, {"v", DataType::Double, true}}};
    const Value nan_one{std::bit_cast<double>(std::uint64_t{0x7ff8000000000001})};
    const Value nan_two{std::bit_cast<double>(std::uint64_t{0x7ff8000000000002})};
    const Value null = Value::null(DataType::Double);
    const SortKey key{KeyColumn{0}};
    ExecutionContext context{ExecutionOptions{65536, ".", 42, false}};
    const auto run = [&](std::vector<Row> rows, const Aggregate& aggregate, RewritePlan::Rewrite rewrite) {
        auto state = std::make_shared<WitnessState>();
        const Grouping grouping = with_witness_counts(schema, Grouping::aggregate({aggregate}));
        auto input = std::make_unique<WitnessPlan>(std::make_unique<ScanPlan>(schema, std::move(rows)), state, WitnessRole::Input);
        auto plan = std::make_unique<RewritePlan>(std::make_unique<InStreamPlan>(std::move(input), key, grouping), std::move(rewrite));
        auto check = WitnessCheck::grouping(key, grouping.aggregates);
        check.streamed = true;
        return std::make_unique<WitnessPlan>(std::move(plan), state, std::move(check));
    };
    const auto keep = [](std::size_t, Row&) {};
    for (const auto& aggregate : {Aggregate::sum(1, "s"), Aggregate::average(1, "a"), Aggregate::min(1, "m"), Aggregate::max(1, "x")}) {
        for (const auto& rows : {std::vector<Row>{Row{{Value{0}, nan_one}}, Row{{Value{0}, nan_two}}},
                                 std::vector<Row>{Row{{Value{0}, nan_two}}, Row{{Value{0}, nan_one}}},
                                 std::vector<Row>{Row{{Value{0}, null}}, Row{{Value{0}, nan_one}}, Row{{Value{0}, nan_two}}},
                                 std::vector<Row>{Row{{Value{0}, nan_one}}, Row{{Value{0}, Value{1.5}}}, Row{{Value{1}, Value{2.5}}}}}) {
            require(drain(*run(rows, aggregate, keep), context) >= 1, "a valid NaN aggregate was rejected");
        }
    }
    const auto replace = [](Value value) {
        return [=](std::size_t index, Row& row) {
            if (index == 0) {
                row.set_value(1, value);
            }
        };
    };
    require_detected(*run({Row{{Value{0}, nan_one}}, Row{{Value{0}, Value{1.0}}}}, Aggregate::sum(1, "s"), replace(Value{1.0})),
                     context, "SUM or AVG");
    require_detected(*run({Row{{Value{0}, Value{1.0}}}, Row{{Value{0}, Value{2.0}}}}, Aggregate::sum(1, "s"), replace(nan_one)),
                     context, "SUM or AVG");
    require(context.memory().used_bytes() == 0, "NaN checks leaked witness memory");
}

void test_three_group_forgery_is_rejected() {
    // These errors are differences of the three key hashes, so they cancel the exact total and the key-weighted sum, and only the squared weight sees them.
    // Other correlated errors can still pass, so this pins one forgery rather than proving a bound.
    const Schema schema{{{"k", DataType::Int64}, {"v", DataType::Int64}}};
    auto state = std::make_shared<WitnessState>();
    const SortKey key{KeyColumn{0}};
    const Grouping grouping = with_witness_counts(schema, Grouping::aggregate({Aggregate::sum(1, "s")}));
    auto input = std::make_unique<WitnessPlan>(
        std::make_unique<ScanPlan>(schema, std::vector<Row>{Row{{Value{0}, Value{0}}}, Row{{Value{2}, Value{0}}}, Row{{Value{3}, Value{0}}}}),
        state, WitnessRole::Input);
    auto plan = std::make_unique<RewritePlan>(std::make_unique<SortPlan>(std::move(input), key, grouping), [](std::size_t index, Row& row) {
        constexpr std::int64_t errors[]{-238857560729124408LL, -763775286717930891LL, 1002632847447055299LL};
        row.set_value(1, Value{errors[index]});
    });
    WitnessPlan output{std::move(plan), state, WitnessCheck::grouping(key, grouping.aggregates)};
    ExecutionContext context{ExecutionOptions{65536, ".", 42, false}};
    require_detected(output, context, "aggregate values");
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
        {"high-bit errors are detected", test_high_bit_errors_are_detected},
        {"streamed groups are checked exactly", test_streamed_groups_are_checked_exactly},
        {"streamed NaN sums match any payload", test_streamed_nan_sums_match_any_payload},
        {"three-group forgery is rejected", test_three_group_forgery_is_rejected},
        {"check validation", test_check_validation},
    });
}
