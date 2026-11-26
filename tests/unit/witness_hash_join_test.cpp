#include "rqe/operator/hash_join.hpp"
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
#include <random>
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

std::unique_ptr<Plan> scan(const std::vector<Tuple>& tuples, const char* text_name) {
    std::vector<Row> rows;
    for (const auto& tuple : tuples) {
        rows.push_back(Row{{tuple.key ? Value{*tuple.key} : Value::null(DataType::Int64), Value{tuple.text}}});
    }
    Schema schema{{{"k", DataType::Int64, true}, {text_name, DataType::String}}};
    return std::make_unique<ScanPlan>(std::move(schema), std::move(rows));
}

// Rows in random order with duplicate keys, NULL keys, and keys only one side has.
std::vector<Tuple> tuples(std::size_t count, std::uint64_t keys, std::size_t null_every, std::size_t payload,
                          const char* tag, std::uint64_t seed) {
    std::mt19937_64 random{seed};
    std::vector<Tuple> result;
    for (std::size_t i = 0; i < count; i++) {
        const auto value = static_cast<std::int64_t>(random() % keys);
        result.push_back({i % null_every == 0 ? std::nullopt : std::optional<std::int64_t>{value},
                          tag + std::to_string(i) + std::string(payload, 'x')});
    }
    return result;
}

struct Fixture {
    std::vector<Tuple> left;
    std::vector<Tuple> right;
};

Fixture small() {
    return {tuples(40, 11, 7, 0, "l", 1), tuples(35, 13, 9, 0, "r", 2)};
}

Fixture large() {
    return {tuples(3000, 400, 13, 40, "l", 3), tuples(2500, 300, 11, 60, "r", 4)};
}

const SortKey key{KeyColumn{0}};

std::unique_ptr<Plan> join(const Fixture& fixture, MergeJoinMode mode, const std::shared_ptr<WitnessState>& state,
                           bool witness_right = true) {
    std::unique_ptr<Plan> left = scan(fixture.left, "lv");
    std::unique_ptr<Plan> right = scan(fixture.right, "rv");
    if (state) {
        left = std::make_unique<WitnessPlan>(std::move(left), state, WitnessRole::Input);
        if (witness_right) {
            right = std::make_unique<WitnessPlan>(std::move(right), state, WitnessRole::RightInput);
        }
    }
    return std::make_unique<HashJoinPlan>(std::move(left), std::move(right), key, key, mode);
}

// Both inputs witnessed, an optional corruption of the join output, then the unordered join output witness.
std::unique_ptr<Plan> witnessed(const Fixture& fixture, MergeJoinMode mode,
                                const std::optional<Corruption>& corruption = std::nullopt, bool witness_right = true) {
    auto state = std::make_shared<WitnessState>();
    auto plan = join(fixture, mode, state, witness_right);
    if (corruption) {
        plan = std::make_unique<TamperPlan>(std::move(plan), corruption->action, corruption->row, corruption->column,
                                            corruption->value);
    }
    return std::make_unique<WitnessPlan>(std::move(plan), state, WitnessCheck::unordered_join(mode, key, key));
}

// Position of the first output row of an unwitnessed join that satisfies the condition.
std::size_t first_row_where(MergeJoinMode mode, const std::function<bool(const Row&)>& condition) {
    ExecutionContext context{ExecutionOptions{1024 * 1024, ".", 42, false}};
    const auto rows = rqe::test::execute(*join(small(), mode, nullptr), context);
    for (std::size_t i = 0; i < rows.size(); i++) {
        if (condition(rows[i])) {
            return i;
        }
    }
    throw std::logic_error("fixture has no such row");
}

const std::vector<MergeJoinMode> join_modes{
    MergeJoinMode::Inner, MergeJoinMode::LeftOuter, MergeJoinMode::RightOuter, MergeJoinMode::FullOuter,
    MergeJoinMode::LeftSemi, MergeJoinMode::RightSemi, MergeJoinMode::LeftAnti, MergeJoinMode::RightAnti,
};

// The witness's spool and sort run in a context of their own, so the join reports the same statistics with or without it.
void test_correct_joins_pass() {
    for (const std::size_t budget : {std::size_t{1024 * 1024}, std::size_t{32768}}) {
        const auto fixture = budget > 65536 ? small() : large();
        for (const auto mode : join_modes) {
            rqe::test::TemporaryDirectory directory;
            ExecutionContext context{ExecutionOptions{budget, directory.path(), 42, false}};
            ExecutionContext plain{ExecutionOptions{budget, directory.path(), 42, false}};
            // The witness's spool shares the budget, so the join may partition differently and emit rows in another order.
            auto witnessed_rows = rqe::test::rendered(*witnessed(fixture, mode), context);
            auto plain_rows = rqe::test::rendered(*join(fixture, mode, nullptr), plain);
            std::sort(witnessed_rows.begin(), witnessed_rows.end());
            std::sort(plain_rows.begin(), plain_rows.end());
            require(witnessed_rows == plain_rows, "the witness changed the join result");
            require(context.memory().used_bytes() == 0, "unordered join witness leaked memory");
            require(context.memory().peak_bytes() <= budget, "witnessed hash join exceeded its budget");
            require(std::filesystem::is_empty(directory.path()), "unordered join witness left its spool behind");
            require(context.stats().sort_metrics.empty() && (budget < 65536 || context.stats().bytes_written == 0),
                    "the witness's own spool or sort reached the join's statistics");
        }
    }
}

// A spilling unordered witness uses diagnostic scratch even when primary Sort quotas cannot hold a single run.
void test_tier_scope() {
    rqe::test::TemporaryDirectory directory;
    const auto fixture = large();
    ExecutionOptions options{32768, directory.path(), 42, false};
    options.storage_tiers = StorageTierOptions{{directory.path() / "unused-ssd", 1}, {directory.path() / "unused-hdd", 1}};
    ExecutionContext checked{options}, plain{options};
    const auto mode = MergeJoinMode::LeftSemi;
    auto expected = rqe::test::rendered(*join(fixture, mode, nullptr), plain);
    auto actual = rqe::test::rendered(*witnessed(fixture, mode), checked);
    std::sort(expected.begin(), expected.end());
    std::sort(actual.begin(), actual.end());
    require(actual == expected && !actual.empty(), "witness scratch changed tier-enabled join results");
    checked.check_storage_cleanup();
    require(std::filesystem::is_empty(directory.path()), "diagnostic scratch leaked");
}

void test_corruptions_are_detected() {
    using Action = TamperPlan::Action;
    const auto unmatched_left = [](const Row& row) { return row.value(2).is_null(); };
    const auto unmatched_right = [](const Row& row) { return row.value(0).is_null(); };
    const std::vector<std::pair<MergeJoinMode, Corruption>> cases{
        {MergeJoinMode::Inner, {Action::Drop, 3, 0, std::nullopt, "joined pairs"}},
        {MergeJoinMode::Inner, {Action::Duplicate, 3, 0, std::nullopt, "joined pairs"}},
        {MergeJoinMode::Inner, {Action::Replace, 3, 3, Value{"forged"}, "joined pairs"}},
        {MergeJoinMode::Inner, {Action::Replace, 3, 2, Value{std::int64_t{999}}, "keys differ"}},
        {MergeJoinMode::Inner, {Action::Replace, 3, 2, Value::null(DataType::Int64), "NULL key"}},
        {MergeJoinMode::LeftOuter,
         {Action::Drop, first_row_where(MergeJoinMode::LeftOuter, unmatched_left), 0, std::nullopt, "unmatched rows"}},
        {MergeJoinMode::RightOuter,
         {Action::Replace, first_row_where(MergeJoinMode::RightOuter, unmatched_right), 3, Value{"forged"},
          "unmatched rows"}},
        {MergeJoinMode::FullOuter,
         {Action::Duplicate, first_row_where(MergeJoinMode::FullOuter, unmatched_right), 0, std::nullopt,
          "unmatched rows"}},
        {MergeJoinMode::LeftSemi, {Action::Drop, 2, 0, std::nullopt, "semi or anti"}},
        {MergeJoinMode::RightSemi, {Action::Duplicate, 2, 0, std::nullopt, "semi or anti"}},
        {MergeJoinMode::LeftAnti, {Action::Replace, 1, 1, Value{"forged"}, "semi or anti"}},
        {MergeJoinMode::RightAnti, {Action::Drop, 0, 0, std::nullopt, "semi or anti"}},
    };
    for (const auto& [mode, corruption] : cases) {
        ExecutionContext context{ExecutionOptions{1024 * 1024, ".", 42, false}};
        require_detected(*witnessed(small(), mode, corruption), context, corruption.reason);
        require(context.memory().used_bytes() == 0, "failed unordered verification leaked memory");
    }
    // Rows in another order are still the same result.
    for (const auto mode : join_modes) {
        ExecutionContext context{ExecutionOptions{1024 * 1024, ".", 42, false}};
        (void)drain(*witnessed(small(), mode, Corruption{Action::Swap, 1, 0, std::nullopt, ""}), context);
    }
}

// A corruption in a spilled join, where the witness's spool and sort also spill.
void test_spilled_corruptions_are_detected() {
    using Action = TamperPlan::Action;
    for (const auto& [mode, corruption] : std::vector<std::pair<MergeJoinMode, Corruption>>{
             {MergeJoinMode::Inner, {Action::Drop, 5000, 0, std::nullopt, "joined pairs"}},
             {MergeJoinMode::FullOuter, {Action::Replace, 7000, 1, Value{"forged"}, "do not match the inputs"}},
             {MergeJoinMode::RightAnti, {Action::Duplicate, 10, 0, std::nullopt, "semi or anti"}}}) {
        rqe::test::TemporaryDirectory directory;
        ExecutionContext context{ExecutionOptions{32768, directory.path(), 42, false}};
        require_detected(*witnessed(large(), mode, corruption), context, corruption.reason);
        require(context.memory().used_bytes() == 0, "failed spilled verification leaked memory");
        require(std::filesystem::is_empty(directory.path()), "failed verification left its spool behind");
    }
}

std::unique_ptr<Plan> witnessed_rows(Schema schema, std::vector<Row> left, std::vector<Row> right, MergeJoinMode mode,
                                     rqe::test::RewritePlan::Rewrite rewrite = nullptr) {
    auto state = std::make_shared<WitnessState>();
    std::unique_ptr<Plan> plan = std::make_unique<HashJoinPlan>(
        std::make_unique<WitnessPlan>(std::make_unique<ScanPlan>(schema, std::move(left)), state, WitnessRole::Input),
        std::make_unique<WitnessPlan>(std::make_unique<ScanPlan>(schema, std::move(right)), state,
                                      WitnessRole::RightInput),
        key, key, mode);
    if (rewrite) {
        plan = std::make_unique<rqe::test::RewritePlan>(std::move(plan), std::move(rewrite));
    }
    return std::make_unique<WitnessPlan>(std::move(plan), state, WitnessCheck::unordered_join(mode, key, key));
}

void test_repairing_within_a_group_is_detected() {
    // The correct pairs are (a,x), (a,y), (b,x), (b,y), so giving every pair the same right half as its left half's first keeps each row's frequency.
    Schema schema{{{"k", DataType::Int64}, {"v", DataType::String}}};
    const std::vector<Row> left{Row{{Value{1}, Value{"a"}}}, Row{{Value{1}, Value{"b"}}}};
    const std::vector<Row> right{Row{{Value{1}, Value{"x"}}}, Row{{Value{1}, Value{"y"}}}};
    for (const auto mode : {MergeJoinMode::Inner, MergeJoinMode::LeftOuter, MergeJoinMode::FullOuter}) {
        ExecutionContext context{ExecutionOptions{65536, ".", 42, false}};
        require(drain(*witnessed_rows(schema, left, right, mode), context) == 4, "correct pairing was rejected");
        require_detected(*witnessed_rows(schema, left, right, mode, [](std::size_t, Row& row) {
            const bool a = std::get<ValueString>(row.value(1).storage()) == "a";
            row.set_value(3, Value{a ? "x" : "y"});
        }), context, "joined pairs");
    }
}

void test_full_outer_all_null_rows() {
    Schema pair{{{"k", DataType::Int64, true}, {"v", DataType::String, true}}};
    const Row all_null{{Value::null(DataType::Int64), Value::null(DataType::String)}};
    const std::vector<Row> left{Row{{Value{1}, Value{"a"}}}, Row{{Value::null(DataType::Int64), Value{"b"}}}, all_null};
    const std::vector<Row> right{Row{{Value{1}, Value{"x"}}}, all_null, all_null};
    ExecutionContext context{ExecutionOptions{65536, ".", 42, false}};
    require(drain(*witnessed_rows(pair, left, right, MergeJoinMode::FullOuter), context) == 5,
            "valid full outer hash join with all-NULL rows was rejected");
    require_detected(*witnessed_rows(pair, left, right, MergeJoinMode::FullOuter, [](std::size_t, Row& row) {
        if (row.value(0).is_null() && row.value(1).is_null() && row.value(2).is_null()) {
            row.set_value(2, Value{std::int64_t{7}});
        }
    }), context, "unmatched rows");
}

// All-NULL padded rows are reconciled only by count, so dropping or duplicating one must still fail.
void test_all_null_rows_are_counted() {
    Schema pair{{{"k", DataType::Int64, true}, {"v", DataType::String, true}}};
    const Row all_null{{Value::null(DataType::Int64), Value::null(DataType::String)}};
    const std::vector<Row> left{Row{{Value{1}, Value{"a"}}}, all_null};
    const std::vector<Row> right{Row{{Value{1}, Value{"x"}}}, all_null};
    ExecutionContext plain{ExecutionOptions{65536, ".", 42, false}};
    const HashJoinPlan unwitnessed{std::make_unique<ScanPlan>(pair, left), std::make_unique<ScanPlan>(pair, right), key, key,
                                   MergeJoinMode::FullOuter};
    const auto rows = rqe::test::execute(unwitnessed, plain);
    std::size_t index = rows.size();
    for (std::size_t i = 0; i < rows.size() && index == rows.size(); i++) {
        if (rows[i].value(0).is_null() && rows[i].value(1).is_null() && rows[i].value(2).is_null() &&
            rows[i].value(3).is_null()) {
            index = i;
        }
    }
    require(index < rows.size(), "the fixture has no all-NULL output row");
    for (const auto action : {TamperPlan::Action::Drop, TamperPlan::Action::Duplicate}) {
        auto state = std::make_shared<WitnessState>();
        std::unique_ptr<Plan> plan = std::make_unique<HashJoinPlan>(
            std::make_unique<WitnessPlan>(std::make_unique<ScanPlan>(pair, left), state, WitnessRole::Input),
            std::make_unique<WitnessPlan>(std::make_unique<ScanPlan>(pair, right), state, WitnessRole::RightInput), key,
            key, MergeJoinMode::FullOuter);
        plan = std::make_unique<TamperPlan>(std::move(plan), action, index);
        const WitnessPlan witnessed{std::move(plan), state, WitnessCheck::unordered_join(MergeJoinMode::FullOuter, key, key)};
        ExecutionContext context{ExecutionOptions{65536, ".", 42, false}};
        require_detected(witnessed, context, "unmatched rows");
    }
}

// A sort above the witnessed join holds nearly all memory when the join ends, so the witness sorts its spool in the share it held back.
// Below 64 KiB a sort above any join runs out of memory, as it does above a merge join of sorted inputs.
void test_verifies_under_a_sort_holding_memory() {
    rqe::test::TemporaryDirectory directory;
    const auto fixture = large();
    for (const std::size_t budget : {std::size_t{65536}, std::size_t{1024 * 1024}}) {
        ExecutionContext context{ExecutionOptions{budget, directory.path(), 42, false}};
        ExecutionContext plain{ExecutionOptions{budget, directory.path(), 42, false}};
        const SortPlan sorted{witnessed(fixture, MergeJoinMode::Inner), SortKey{KeyColumn{1}, KeyColumn{3}}};
        require(drain(sorted, context) == drain(*join(fixture, MergeJoinMode::Inner, nullptr), plain),
                "the sort over a witnessed hash join lost rows");
        require(context.memory().peak_bytes() <= budget, "the sort and the witness exceeded their budget");
        require(std::filesystem::is_empty(directory.path()), "the sort or the witness left files behind");
    }
}

void test_missing_right_witness_is_reported() {
    ExecutionContext context{ExecutionOptions{1024 * 1024, ".", 42, false}};
    require_detected(*witnessed(small(), MergeJoinMode::Inner, std::nullopt, false), context,
                     "input witnesses on both sides");
}

void test_validation() {
    auto state = std::make_shared<WitnessState>();
    const SortKey both{KeyColumn{0}, KeyColumn{1}};
    for (const auto mode : {MergeJoinMode::Intersect, MergeJoinMode::Union, MergeJoinMode::Except}) {
        require_throws<std::invalid_argument>([&] {
            WitnessPlan plan{scan({}, "v"), state, WitnessCheck::unordered_join(mode, both, both)};
        }, "unordered set operation check accepted");
    }
    require_throws<std::invalid_argument>([&] {
        auto check = WitnessCheck::multiset();
        check.unordered = true;
        WitnessPlan plan{scan({}, "v"), state, std::move(check)};
    }, "unordered check of another operator accepted");
}

}

int main() {
    return rqe::test::run_tests({
        {"correct joins pass", test_correct_joins_pass},
        {"tier quota scope", test_tier_scope},
        {"corruptions are detected", test_corruptions_are_detected},
        {"spilled corruptions are detected", test_spilled_corruptions_are_detected},
        {"re-pairing within a group is detected", test_repairing_within_a_group_is_detected},
        {"full outer all-NULL rows", test_full_outer_all_null_rows},
        {"all-NULL rows are counted", test_all_null_rows_are_counted},
        {"verifies under a sort holding memory", test_verifies_under_a_sort_holding_memory},
        {"missing right witness is reported", test_missing_right_witness_is_reported},
        {"validation", test_validation},
    });
}
