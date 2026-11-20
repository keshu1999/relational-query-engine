#include "rqe/operator/filter.hpp"
#include "rqe/operator/merge_join.hpp"
#include "rqe/operator/scan.hpp"
#include "rqe/operator/sort.hpp"
#include "rqe/operator/witness.hpp"
#include "rqe/execution/execution_context.hpp"
#include "common/execution_helpers.hpp"
#include "common/join_tuples.hpp"
#include "common/file_helpers.hpp"
#include "common/tamper_plan.hpp"
#include "common/test_helpers.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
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

using rqe::test::Tuple;

std::unique_ptr<Plan> sorted(const std::vector<Tuple>& tuples, const char* text_name, const SortKey& key) {
    std::vector<Row> rows;
    for (const auto& tuple : tuples) {
        rows.push_back(Row{{tuple.key ? Value{*tuple.key} : Value::null(DataType::Int64), Value{tuple.text}}});
    }
    Schema schema{{{"k", DataType::Int64, true}, {text_name, DataType::String}}};
    return std::make_unique<SortPlan>(std::make_unique<ScanPlan>(std::move(schema), std::move(rows)), key);
}

// Duplicates on both sides, NULL keys, and keys unmatched on either side.
std::vector<Tuple> left_tuples() {
    std::vector<Tuple> tuples;
    for (int i = 0; i < 40; i++) {
        tuples.push_back({i % 7 == 0 ? std::nullopt : std::optional<std::int64_t>{(i * 3) % 11},
                          "l" + std::to_string(i)});
    }
    return tuples;
}

std::vector<Tuple> right_tuples() {
    std::vector<Tuple> tuples;
    for (int i = 0; i < 35; i++) {
        tuples.push_back({i % 9 == 0 ? std::nullopt : std::optional<std::int64_t>{(i * 5) % 13},
                          "r" + std::to_string(i)});
    }
    return tuples;
}

// Set operation inputs share one column name and overlap on several rows.
std::vector<Tuple> set_tuples(int count, int modulus, int labels) {
    std::vector<Tuple> tuples;
    for (int i = 0; i < count; i++) {
        tuples.push_back({i % 5 == 0 ? std::nullopt : std::optional<std::int64_t>{i % modulus},
                          "x" + std::to_string(i % labels)});
    }
    return tuples;
}

bool is_set(MergeJoinMode mode) {
    return mode == MergeJoinMode::Intersect || mode == MergeJoinMode::Union || mode == MergeJoinMode::Except;
}

std::unique_ptr<Plan> join(MergeJoinMode mode, const SortKey& key, std::shared_ptr<WitnessState> state,
                           bool witness_right = true) {
    const bool set = is_set(mode);
    const SortKey sort_key = set ? SortKey{key[0], KeyColumn{1}} : key;
    std::unique_ptr<Plan> left = set ? sorted(set_tuples(30, 4, 3), "v", sort_key) : sorted(left_tuples(), "lv", sort_key);
    std::unique_ptr<Plan> right = set ? sorted(set_tuples(25, 5, 2), "v", sort_key) : sorted(right_tuples(), "rv", sort_key);
    if (state) {
        left = std::make_unique<WitnessPlan>(std::move(left), state, WitnessRole::Input);
        if (witness_right) {
            right = std::make_unique<WitnessPlan>(std::move(right), state, WitnessRole::RightInput);
        }
    }
    return std::make_unique<MergeJoinPlan>(std::move(left), std::move(right), sort_key, sort_key, mode);
}

// Both inputs witnessed, an optional corruption of the join output, then the join output witness.
std::unique_ptr<Plan> witnessed_join(MergeJoinMode mode, const SortKey& key,
                                     const std::optional<Corruption>& corruption = std::nullopt,
                                     bool witness_right = true) {
    auto state = std::make_shared<WitnessState>();
    const SortKey check_key = is_set(mode) ? SortKey{key[0], KeyColumn{1}} : key;
    auto plan = join(mode, key, state, witness_right);
    if (corruption) {
        plan = std::make_unique<TamperPlan>(std::move(plan), corruption->action, corruption->row, corruption->column,
                                            corruption->value);
    }
    return std::make_unique<WitnessPlan>(std::move(plan), state, WitnessCheck::join(mode, check_key, check_key));
}

// Position of the first output row of an unwitnessed join that satisfies the condition.
std::size_t first_row_where(MergeJoinMode mode, const std::function<bool(const Row&)>& condition) {
    ExecutionContext context{ExecutionOptions{1024 * 1024, ".", 42, false}};
    const auto rows = rqe::test::execute(*join(mode, SortKey{KeyColumn{0}}, nullptr), context);
    for (std::size_t i = 0; i < rows.size(); i++) {
        if (condition(rows[i])) {
            return i;
        }
    }
    throw std::logic_error("fixture has no such row");
}

const std::vector<MergeJoinMode> all_modes{
    MergeJoinMode::Inner, MergeJoinMode::LeftOuter, MergeJoinMode::RightOuter, MergeJoinMode::FullOuter,
    MergeJoinMode::LeftSemi, MergeJoinMode::RightSemi, MergeJoinMode::LeftAnti, MergeJoinMode::RightAnti,
    MergeJoinMode::Intersect, MergeJoinMode::Union, MergeJoinMode::Except,
};

void test_correct_joins_pass() {
    for (const auto null_order : {NullOrder::Last, NullOrder::First}) {
        const SortKey key{KeyColumn{0, SortDirection::Ascending, null_order}};
        for (const auto mode : all_modes) {
            ExecutionContext context{ExecutionOptions{1024 * 1024, ".", 42, false}};
            ExecutionContext plain{ExecutionOptions{1024 * 1024, ".", 42, false}};
            require(rqe::test::rendered(*witnessed_join(mode, key), context) ==
                        rqe::test::rendered(*join(mode, key, nullptr), plain),
                    "the witness changed the join result");
            require(context.memory().used_bytes() == 0, "join witness leaked memory");
        }
    }
}

void test_spilled_group_passes_within_budget() {
    // The 300-row right group spills under 32 KiB, and the witness pairs both sides' group facts without holding the groups.
    rqe::test::TemporaryDirectory directory;
    std::vector<Tuple> left;
    std::vector<Tuple> right;
    for (int i = 0; i < 40; i++) {
        left.push_back({1, "l" + std::to_string(i)});
    }
    for (int i = 0; i < 300; i++) {
        right.push_back({1, std::string(120, 'r') + std::to_string(i)});
    }
    const SortKey key{KeyColumn{0}};
    auto state = std::make_shared<WitnessState>();
    auto plan = std::make_unique<MergeJoinPlan>(
        std::make_unique<WitnessPlan>(sorted(left, "lv", key), state, WitnessRole::Input),
        std::make_unique<WitnessPlan>(sorted(right, "rv", key), state, WitnessRole::RightInput), key, key,
        MergeJoinMode::Inner);
    WitnessPlan output{std::move(plan), state, WitnessCheck::join(MergeJoinMode::Inner, key, key)};
    ExecutionContext context{ExecutionOptions{32768, directory.path(), 42, false}};
    require(drain(output, context) == 40 * 300, "witnessed spilled join lost pairs");
    require(context.stats().bytes_written > 0, "the large group did not spill");
    require(context.memory().peak_bytes() <= 32768, "witnessed join exceeded its budget");
    require(std::filesystem::is_empty(directory.path()), "witnessed join left run files behind");
}

void test_join_corruptions_are_detected() {
    using Action = TamperPlan::Action;
    const SortKey key{KeyColumn{0}};
    const std::vector<std::pair<MergeJoinMode, Corruption>> cases{
        {MergeJoinMode::Inner, {Action::Drop, 3, 0, std::nullopt, "joined pairs"}},
        {MergeJoinMode::Inner, {Action::Duplicate, 3, 0, std::nullopt, "joined pairs"}},
        {MergeJoinMode::Inner, {Action::Replace, 3, 3, Value{"forged"}, "joined pairs"}},
        {MergeJoinMode::Inner, {Action::Replace, 3, 2, Value{std::int64_t{999}}, "keys differ"}},
        {MergeJoinMode::Inner, {Action::Replace, 3, 2, Value::null(DataType::Int64), "NULL key"}},
        {MergeJoinMode::LeftOuter,
         {Action::Drop, first_row_where(MergeJoinMode::LeftOuter, [](const Row& row) { return row.value(2).is_null(); }),
          0, std::nullopt, "unmatched rows"}},
        {MergeJoinMode::RightOuter,
         {Action::Replace, first_row_where(MergeJoinMode::RightOuter, [](const Row& row) { return row.value(0).is_null(); }),
          3, Value{"forged"}, "unmatched rows"}},
        {MergeJoinMode::FullOuter,
         {Action::Drop, first_row_where(MergeJoinMode::FullOuter, [](const Row& row) { return row.value(0).is_null(); }),
          0, std::nullopt, "unmatched rows"}},
        {MergeJoinMode::LeftSemi, {Action::Drop, 2, 0, std::nullopt, "semi or anti"}},
        {MergeJoinMode::RightSemi, {Action::Duplicate, 2, 0, std::nullopt, "semi or anti"}},
        {MergeJoinMode::LeftAnti, {Action::Replace, 1, 1, Value{"forged"}, "semi or anti"}},
        {MergeJoinMode::RightAnti, {Action::Drop, 0, 0, std::nullopt, "semi or anti"}},
        {MergeJoinMode::Intersect, {Action::Drop, 1, 0, std::nullopt, "set operation"}},
        {MergeJoinMode::Union, {Action::Duplicate, 1, 0, std::nullopt, "repeated key"}},
        {MergeJoinMode::Except, {Action::Drop, 0, 0, std::nullopt, "set operation"}},
        {MergeJoinMode::Union, {Action::Swap, 1, 0, std::nullopt, "out-of-order"}},
    };
    for (const auto& [mode, corruption] : cases) {
        ExecutionContext context{ExecutionOptions{1024 * 1024, ".", 42, false}};
        require_detected(*witnessed_join(mode, key, corruption), context, corruption.reason);
        require(context.memory().used_bytes() == 0, "failed join verification leaked memory");
    }
}

// Both inputs witnessed around one MergeJoin over pre-sorted rows, with an optional rewrite of the join output.
std::unique_ptr<Plan> witnessed_rows(Schema schema, std::vector<Row> left, std::vector<Row> right, MergeJoinMode mode,
                                     rqe::test::RewritePlan::Rewrite rewrite = nullptr) {
    const SortKey key{KeyColumn{0}};
    auto state = std::make_shared<WitnessState>();
    std::unique_ptr<Plan> plan = std::make_unique<MergeJoinPlan>(
        std::make_unique<WitnessPlan>(std::make_unique<ScanPlan>(schema, std::move(left)), state, WitnessRole::Input),
        std::make_unique<WitnessPlan>(std::make_unique<ScanPlan>(schema, std::move(right)), state,
                                      WitnessRole::RightInput),
        key, key, mode);
    if (rewrite) {
        plan = std::make_unique<rqe::test::RewritePlan>(std::move(plan), std::move(rewrite));
    }
    return std::make_unique<WitnessPlan>(std::move(plan), state, WitnessCheck::join(mode, key, key));
}

void test_repairing_within_a_group_is_detected() {
    // The correct pairs are (a,x), (a,y), (b,x), (b,y).
    // Emitting (a,x), (a,x), (b,y), (b,y) instead keeps every row's frequency.
    Schema schema{{{"k", DataType::Int64}, {"v", DataType::String}}};
    const std::vector<Row> left{Row{{Value{1}, Value{"a"}}}, Row{{Value{1}, Value{"b"}}}};
    const std::vector<Row> right{Row{{Value{1}, Value{"x"}}}, Row{{Value{1}, Value{"y"}}}};
    for (const auto mode : {MergeJoinMode::Inner, MergeJoinMode::LeftOuter, MergeJoinMode::FullOuter}) {
        ExecutionContext context{ExecutionOptions{65536, ".", 42, false}};
        require(drain(*witnessed_rows(schema, left, right, mode), context) == 4, "correct pairing was rejected");
        require_detected(*witnessed_rows(schema, left, right, mode, [](std::size_t index, Row& row) {
            if (index == 1) {
                row.set_value(3, Value{"x"});
            } else if (index == 2) {
                row.set_value(3, Value{"y"});
            }
        }), context, "joined pairs");
    }
}

void test_full_outer_all_null_rows() {
    // Entirely NULL rows never match, so each side's appears padded, and the output alone cannot tell which side it came from.
    Schema single{{{"k", DataType::Int64, true}}};
    const Row null_row{{Value::null(DataType::Int64)}};
    ExecutionContext context{ExecutionOptions{65536, ".", 42, false}};
    require(drain(*witnessed_rows(single, {null_row}, {null_row}, MergeJoinMode::FullOuter), context) == 2,
            "valid full outer join of NULL keys was rejected");

    Schema pair{{{"k", DataType::Int64, true}, {"v", DataType::String, true}}};
    const Row all_null{{Value::null(DataType::Int64), Value::null(DataType::String)}};
    const std::vector<Row> left{Row{{Value{1}, Value{"a"}}}, Row{{Value::null(DataType::Int64), Value{"b"}}}, all_null};
    const std::vector<Row> right{Row{{Value{1}, Value{"x"}}}, all_null, all_null};
    require(drain(*witnessed_rows(pair, left, right, MergeJoinMode::FullOuter), context) == 5,
            "valid full outer join with all-NULL rows was rejected");
    require_detected(*witnessed_rows(pair, left, right, MergeJoinMode::FullOuter, [](std::size_t index, Row& row) {
        if (index == 4) {
            row.set_value(2, Value{std::int64_t{7}});
        }
    }), context, "unmatched rows");
}

// An all-NULL padded row may come from either side, so the witness reconciles such rows by count, which only dropping or duplicating one can show.
void test_all_null_rows_are_counted() {
    Schema pair{{{"k", DataType::Int64, true}, {"v", DataType::String, true}}};
    const Row all_null{{Value::null(DataType::Int64), Value::null(DataType::String)}};
    const std::vector<Row> left{Row{{Value{1}, Value{"a"}}}, all_null};
    const std::vector<Row> right{Row{{Value{1}, Value{"x"}}}, all_null};
    const SortKey key{KeyColumn{0}};
    ExecutionContext plain{ExecutionOptions{65536, ".", 42, false}};
    const MergeJoinPlan unwitnessed{std::make_unique<ScanPlan>(pair, left), std::make_unique<ScanPlan>(pair, right), key, key,
                                    MergeJoinMode::FullOuter};
    const auto rows = rqe::test::execute(unwitnessed, plain);
    const auto found = std::find_if(rows.begin(), rows.end(), [](const Row& row) {
        return row.value(0).is_null() && row.value(1).is_null() && row.value(2).is_null() && row.value(3).is_null();
    });
    require(found != rows.end(), "the fixture has no all-NULL output row");
    const auto index = static_cast<std::size_t>(found - rows.begin());
    for (const auto action : {TamperPlan::Action::Drop, TamperPlan::Action::Duplicate}) {
        auto state = std::make_shared<WitnessState>();
        std::unique_ptr<Plan> plan = std::make_unique<MergeJoinPlan>(
            std::make_unique<WitnessPlan>(std::make_unique<ScanPlan>(pair, left), state, WitnessRole::Input),
            std::make_unique<WitnessPlan>(std::make_unique<ScanPlan>(pair, right), state, WitnessRole::RightInput), key,
            key, MergeJoinMode::FullOuter);
        plan = std::make_unique<TamperPlan>(std::move(plan), action, index);
        const WitnessPlan witnessed{std::move(plan), state, WitnessCheck::join(MergeJoinMode::FullOuter, key, key)};
        ExecutionContext context{ExecutionOptions{65536, ".", 42, false}};
        require_detected(witnessed, context, "unmatched rows");
    }
}

void test_skewed_keys_keep_the_witness_bounded() {
    // Two thousand keys below the other side's only key must be settled as unmatched while they stream, not queued.
    // Single-column rows let the set operations, whose keys must cover every column, share the fixture.
    Schema schema{{{"k", DataType::Int64}}};
    std::vector<Row> many;
    for (int key = 0; key < 2000; key++) {
        many.push_back(Row{{Value{key}}});
    }
    const std::vector<Row> one{Row{{Value{3000}}}};
    for (const auto mode : {MergeJoinMode::Inner, MergeJoinMode::FullOuter, MergeJoinMode::LeftAnti,
                            MergeJoinMode::Union}) {
        for (const bool many_on_left : {true, false}) {
            ExecutionContext context{ExecutionOptions{16384, ".", 42, false}};
            auto plan = many_on_left ? witnessed_rows(schema, many, one, mode) : witnessed_rows(schema, one, many, mode);
            (void)drain(*plan, context);
            require(context.memory().peak_bytes() <= 4096, "skewed join witness held completed groups in memory");
        }
    }
}

// A set operation row that keeps key order but is wrong for the operation fails: one from neither input, or one the operation excludes.
void test_set_operation_forgeries_are_detected() {
    const Schema schema{{{"k", DataType::Int64, true}, {"v", DataType::String}}};
    const SortKey key{KeyColumn{0}, KeyColumn{1}};
    const std::vector<Row> left{Row{{Value{1}, Value{"a"}}}, Row{{Value{3}, Value{"c"}}}};
    const std::vector<Row> right{Row{{Value{2}, Value{"b"}}}, Row{{Value{3}, Value{"c"}}}};
    const auto forged = [&](MergeJoinMode mode, std::size_t index, std::int64_t k, std::string v) {
        auto state = std::make_shared<WitnessState>();
        std::unique_ptr<Plan> plan = std::make_unique<MergeJoinPlan>(
            std::make_unique<WitnessPlan>(std::make_unique<ScanPlan>(schema, left), state, WitnessRole::Input),
            std::make_unique<WitnessPlan>(std::make_unique<ScanPlan>(schema, right), state, WitnessRole::RightInput), key,
            key, mode);
        plan = std::make_unique<rqe::test::RewritePlan>(std::move(plan), [index, k, v](std::size_t i, Row& row) {
            if (i == index) {
                row = Row{{Value{k}, Value{v}}};
            }
        });
        return std::make_unique<WitnessPlan>(std::move(plan), state, WitnessCheck::join(mode, key, key));
    };
    ExecutionContext context{ExecutionOptions{1024 * 1024, ".", 42, false}};
    require_detected(*forged(MergeJoinMode::Union, 1, 2, "z"), context, "set operation");
    require_detected(*forged(MergeJoinMode::Except, 0, 3, "c"), context, "set operation");
    require_detected(*forged(MergeJoinMode::Intersect, 0, 1, "a"), context, "set operation");
    require(context.memory().used_bytes() == 0, "set operation verification leaked memory");
}

void test_missing_right_witness_is_reported() {
    ExecutionContext context{ExecutionOptions{1024 * 1024, ".", 42, false}};
    require_detected(*witnessed_join(MergeJoinMode::Inner, SortKey{KeyColumn{0}}, std::nullopt, false), context,
                     "input witnesses on both sides");
}

std::unique_ptr<Plan> witnessed_filter(const std::optional<Corruption>& corruption = std::nullopt) {
    auto state = std::make_shared<WitnessState>();
    const SortKey key{KeyColumn{0}};
    auto input = std::make_unique<WitnessPlan>(sorted(left_tuples(), "lv", key), state, WitnessRole::Input);
    Schema schema{{{"k", DataType::Int64, true}, {"lv", DataType::String}}};
    auto predicate = column_equals(0, Value{std::int64_t{3}}, schema);
    std::unique_ptr<Plan> plan = std::make_unique<FilterPlan>(std::move(input), predicate);
    if (corruption) {
        plan = std::make_unique<TamperPlan>(std::move(plan), corruption->action, corruption->row, corruption->column,
                                            corruption->value);
    }
    return std::make_unique<WitnessPlan>(std::move(plan), state, WitnessCheck::filter(predicate));
}

void test_filter_witness() {
    ExecutionContext context{ExecutionOptions{1024 * 1024, ".", 42, false}};
    require(drain(*witnessed_filter(), context) > 1, "filter fixture selected too few rows");
    using Action = TamperPlan::Action;
    require_detected(*witnessed_filter(Corruption{Action::Drop, 0, 0, std::nullopt, ""}), context,
                     "qualifying input rows");
    require_detected(*witnessed_filter(Corruption{Action::Replace, 0, 1, Value{"forged"}, ""}), context,
                     "qualifying input rows");
    require_detected(*witnessed_filter(Corruption{Action::Duplicate, 0, 0, std::nullopt, ""}), context,
                     "qualifying input rows");
    require_detected(*witnessed_filter(Corruption{Action::Replace, 0, 0, Value{std::int64_t{4}}, ""}), context,
                     "fails the filter predicate");
    require(context.memory().used_bytes() == 0, "filter witness leaked memory");
}

void test_validation() {
    auto state = std::make_shared<WitnessState>();
    const SortKey key{KeyColumn{0}};
    require_throws<std::invalid_argument>([&] {
        WitnessPlan plan{sorted({}, "lv", key), state, WitnessCheck::filter(RowPredicate{})};
    }, "filter check without a predicate accepted");
    require_throws<std::invalid_argument>([&] {
        WitnessPlan plan{sorted({}, "lv", key), state,
                         WitnessCheck::join(MergeJoinMode::Inner, key, SortKey{KeyColumn{0}, KeyColumn{1}})};
    }, "join check with keys of different lengths accepted");
    require_throws<std::invalid_argument>([&] {
        WitnessPlan plan{sorted({}, "lv", key), state, WitnessRole::RightInput, key};
    }, "right input with verification accepted");
}

}

int main() {
    return rqe::test::run_tests({
        {"correct joins pass", test_correct_joins_pass},
        {"spilled group passes within budget", test_spilled_group_passes_within_budget},
        {"join corruptions are detected", test_join_corruptions_are_detected},
        {"re-pairing within a group is detected", test_repairing_within_a_group_is_detected},
        {"full outer all-NULL rows", test_full_outer_all_null_rows},
        {"all-NULL rows are counted", test_all_null_rows_are_counted},
        {"set operation forgeries are detected", test_set_operation_forgeries_are_detected},
        {"skewed keys keep the witness bounded", test_skewed_keys_keep_the_witness_bounded},
        {"missing right witness is reported", test_missing_right_witness_is_reported},
        {"filter witness", test_filter_witness},
        {"validation", test_validation},
    });
}
