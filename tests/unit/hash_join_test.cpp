#include "rqe/operator/hash_join.hpp"
#include "rqe/operator/merge_join.hpp"
#include "rqe/operator/scan.hpp"
#include "rqe/operator/sort.hpp"
#include "rqe/execution/execution_context.hpp"
#include "rqe/execution/interrupt.hpp"
#include "common/execution_helpers.hpp"
#include "common/failing_plan.hpp"
#include "common/file_helpers.hpp"
#include "common/interrupting_plan.hpp"
#include "common/join_tuples.hpp"
#include "common/test_helpers.hpp"

#include <algorithm>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace {

using namespace rqe;
using rqe::test::FailingPlan;
using rqe::test::execute;
using rqe::test::describe;
using rqe::test::require;
using rqe::test::to_row;
using rqe::test::Tuple;
using rqe::test::tuple_schema;
using rqe::test::require_throws;

std::unique_ptr<Plan> scan(const std::vector<Tuple>& tuples, const char* text_name) {
    std::vector<Row> rows;
    for (const auto& tuple : tuples) {
        rows.push_back(to_row(tuple));
    }
    return std::make_unique<ScanPlan>(tuple_schema(text_name), std::move(rows));
}

bool pairs_rows(MergeJoinMode mode) {
    return mode == MergeJoinMode::Inner || mode == MergeJoinMode::LeftOuter || mode == MergeJoinMode::RightOuter ||
           mode == MergeJoinMode::FullOuter;
}

// Every join mode under SQL semantics, from the right rows grouped by key, written apart from the engine.
std::vector<std::string> join_oracle(const std::vector<Tuple>& left, const std::vector<Tuple>& right,
                                     MergeJoinMode mode) {
    std::map<std::int64_t, std::vector<std::size_t>> by_key;
    for (std::size_t j = 0; j < right.size(); j++) {
        if (right[j].key) {
            by_key[*right[j].key].push_back(j);
        }
    }
    std::vector<std::string> rows;
    std::vector<bool> right_matched(right.size(), false);
    for (const auto& tuple : left) {
        const auto found = tuple.key ? by_key.find(*tuple.key) : by_key.end();
        const bool matched = found != by_key.end();
        if (matched) {
            for (const auto j : found->second) {
                right_matched[j] = true;
                if (pairs_rows(mode)) {
                    rows.push_back(describe(tuple) + describe(right[j]));
                }
            }
        }
        if (!matched && (mode == MergeJoinMode::LeftOuter || mode == MergeJoinMode::FullOuter)) {
            rows.push_back(describe(tuple) + describe(std::nullopt));
        }
        if ((matched && mode == MergeJoinMode::LeftSemi) || (!matched && mode == MergeJoinMode::LeftAnti)) {
            rows.push_back(describe(tuple));
        }
    }
    for (std::size_t j = 0; j < right.size(); j++) {
        const bool matched = right_matched[j];
        if (!matched && (mode == MergeJoinMode::RightOuter || mode == MergeJoinMode::FullOuter)) {
            rows.push_back(describe(std::nullopt) + describe(right[j]));
        }
        if ((matched && mode == MergeJoinMode::RightSemi) || (!matched && mode == MergeJoinMode::RightAnti)) {
            rows.push_back(describe(right[j]));
        }
    }
    std::sort(rows.begin(), rows.end());
    return rows;
}

// Streams the join, so a large result never sits in the budget, and checks the budget and the temporary directory afterwards.
std::vector<std::string> run(const Plan& plan, ExecutionContext& context) {
    std::vector<std::string> rows;
    auto iterator = plan.make_iterator(context);
    iterator->open();
    Row row;
    while (iterator->next(row)) {
        rows.push_back(describe(row));
    }
    iterator->close();
    row = Row{};
    require(context.memory().used_bytes() == 0, "hash join leaked memory");
    require(context.memory().peak_bytes() <= context.memory().limit_bytes(), "hash join exceeded its budget");
    std::sort(rows.begin(), rows.end());
    return rows;
}

const std::vector<MergeJoinMode> join_modes{
    MergeJoinMode::Inner, MergeJoinMode::LeftOuter, MergeJoinMode::RightOuter, MergeJoinMode::FullOuter,
    MergeJoinMode::LeftSemi, MergeJoinMode::RightSemi, MergeJoinMode::LeftAnti, MergeJoinMode::RightAnti,
};

const SortKey key{KeyColumn{0}};

// Rows in random order with duplicate keys, NULL keys, keys only one side has, and payloads of varying length.
std::vector<Tuple> tuples(std::size_t count, std::int64_t keys, int null_every, std::size_t payload, const char* tag,
                          std::uint64_t seed) {
    std::mt19937_64 random{seed};
    std::vector<Tuple> result;
    for (std::size_t i = 0; i < count; i++) {
        const bool null_key = null_every > 0 && i % static_cast<std::size_t>(null_every) == 0;
        const auto value = static_cast<std::int64_t>(random() % static_cast<std::uint64_t>(keys));
        result.push_back({null_key ? std::nullopt : std::optional<std::int64_t>{value},
                          tag + std::to_string(i) + std::string(payload + random() % (payload + 1), 'x')});
    }
    return result;
}

HashJoinMetrics last_metrics(const ExecutionContext& context) {
    require(!context.stats().hash_join_metrics.empty(), "hash join recorded no metrics");
    return context.stats().hash_join_metrics.back();
}

void test_every_join_mode_matches_the_oracle() {
    const auto left = tuples(40, 11, 7, 2, "l", 1);
    const auto right = tuples(35, 13, 9, 2, "r", 2);
    for (const auto mode : join_modes) {
        ExecutionContext context{ExecutionOptions{1024 * 1024, ".", 42, false}};
        HashJoinPlan plan{scan(left, "lv"), scan(right, "rv"), key, key, mode};
        require(run(plan, context) == join_oracle(left, right, mode), "hash join result differs from the oracle");
        const auto metrics = last_metrics(context);
        require(metrics.probe_rows == left.size() && metrics.build_rows == right.size(),
                "hash join miscounted its input rows");
        require(metrics.spilled_partitions == 0 && context.stats().bytes_written == 0,
                "a join that fits in memory spilled");
    }
}

void test_join_schemas() {
    HashJoinPlan inner{scan({}, "lv"), scan({}, "rv"), key, key, MergeJoinMode::Inner};
    MergeJoinPlan merge{scan({}, "lv"), scan({}, "rv"), key, key, MergeJoinMode::Inner};
    require(inner.schema().column_count() == 4 && inner.schema().column(3).name == "rv" &&
            inner.schema().column(1).nullable == merge.schema().column(1).nullable,
            "inner hash join must keep both schemas as the merge join does");
    HashJoinPlan full{scan({}, "lv"), scan({}, "rv"), key, key, MergeJoinMode::FullOuter};
    require(full.schema().column(1).nullable && full.schema().column(3).nullable,
            "full outer hash join must make both sides nullable");
    HashJoinPlan semi{scan({}, "lv"), scan({}, "rv"), key, key, MergeJoinMode::RightSemi};
    require(semi.schema().column_count() == 2 && semi.schema().column(1).name == "rv",
            "right semi hash join must return the right schema");
}

// Budgets that spill once and that spill again inside later passes, so every mode runs through partition files and both build sides.
void test_spilled_joins_match_the_oracle() {
    const auto left = tuples(3000, 400, 13, 40, "l", 3);
    const auto right = tuples(2500, 300, 11, 60, "r", 4);
    for (const std::size_t budget : {std::size_t{65536}, std::size_t{32768}}) {
        for (const auto mode : join_modes) {
            rqe::test::TemporaryDirectory directory;
            ExecutionContext context{ExecutionOptions{budget, directory.path(), 42, false}};
            HashJoinPlan plan{scan(left, "lv"), scan(right, "rv"), key, key, mode};
            require(run(plan, context) == join_oracle(left, right, mode), "spilled hash join differs from the oracle");
            const auto metrics = last_metrics(context);
            require(metrics.spilled_partitions > 0 && metrics.partition_passes > 0,
                    "a join larger than its budget did not partition");
            require(std::filesystem::is_empty(directory.path()), "spilled hash join left run files behind");
        }
    }
}

void test_recursive_partitioning() {
    const auto left = tuples(4000, 5000, 0, 80, "l", 5);
    const auto right = tuples(20000, 5000, 0, 80, "r", 6);
    rqe::test::TemporaryDirectory directory;
    ExecutionContext context{ExecutionOptions{32768, directory.path(), 42, false}};
    HashJoinPlan plan{scan(left, "lv"), scan(right, "rv"), key, key, MergeJoinMode::FullOuter};
    require(run(plan, context) == join_oracle(left, right, MergeJoinMode::FullOuter),
            "recursively partitioned hash join differs from the oracle");
    const auto metrics = last_metrics(context);
    require(metrics.deepest_pass >= 2, "partitions too large for memory were not partitioned again");
    require(metrics.reversed_passes > 0, "later passes did not build on the smaller left side");
    require(std::filesystem::is_empty(directory.path()), "recursive hash join left run files behind");
}

// A key with more rows than memory holds cannot be split by hashing, so its partition joins chunk by chunk.
void test_single_key_partitions() {
    std::vector<Tuple> left;
    std::vector<Tuple> right;
    for (int i = 0; i < 150; i++) {
        left.push_back({i % 3 == 0 ? std::optional<std::int64_t>{7} : std::optional<std::int64_t>{i}, "l" + std::to_string(i)});
    }
    for (int i = 0; i < 2000; i++) {
        right.push_back({7, "r" + std::to_string(i) + std::string(100, 'y')});
    }
    right.push_back({std::nullopt, "unkeyed"});
    for (const auto mode : join_modes) {
        rqe::test::TemporaryDirectory directory;
        ExecutionContext context{ExecutionOptions{65536, directory.path(), 42, false}};
        HashJoinPlan plan{scan(left, "lv"), scan(right, "rv"), key, key, mode};
        require(run(plan, context) == join_oracle(left, right, mode), "single-key partition differs from the oracle");
        require(last_metrics(context).single_key_partitions > 0, "the one-key partition was partitioned again");
        require(std::filesystem::is_empty(directory.path()), "single-key join left run files behind");
    }
    // Both sides on one key, too many rows for one chunk, so the right side is read once per chunk of the left.
    std::vector<Tuple> wide_left;
    std::vector<Tuple> wide_right;
    for (int i = 0; i < 400; i++) {
        wide_left.push_back({1, "l" + std::to_string(i) + std::string(120, 'l')});
        wide_right.push_back({1, "r" + std::to_string(i) + std::string(120, 'r')});
    }
    for (const auto mode : {MergeJoinMode::Inner, MergeJoinMode::LeftSemi, MergeJoinMode::RightAnti}) {
        rqe::test::TemporaryDirectory directory;
        ExecutionContext context{ExecutionOptions{32768, directory.path(), 42, false}};
        HashJoinPlan plan{scan(wide_left, "lv"), scan(wide_right, "rv"), key, key, mode};
        require(run(plan, context) == join_oracle(wide_left, wide_right, mode),
                "chunked single-key join differs from the oracle");
    }
}

// Semi and anti joins over keys with many rows on both sides, in memory and partitioned with reversed roles.
// One walk flags a key's build rows for every later probe row, so 5,000 probe rows on one key do not each walk 5,000 build rows.
void test_semi_and_anti_joins_on_heavy_keys() {
    std::vector<Tuple> left;
    std::vector<Tuple> right;
    for (int i = 0; i < 5000; i++) {
        left.push_back({i % 50 == 0 ? std::optional<std::int64_t>{i} : std::optional<std::int64_t>{7}, "l" + std::to_string(i)});
        right.push_back({i % 40 == 0 ? std::optional<std::int64_t>{i + 1} : std::optional<std::int64_t>{7},
                         "r" + std::to_string(i) + std::string(30, 'y')});
    }
    for (const auto mode : {MergeJoinMode::LeftSemi, MergeJoinMode::RightSemi, MergeJoinMode::LeftAnti,
                            MergeJoinMode::RightAnti}) {
        for (const std::size_t budget : {std::size_t{4 * 1024 * 1024}, std::size_t{65536}}) {
            rqe::test::TemporaryDirectory directory;
            ExecutionContext context{ExecutionOptions{budget, directory.path(), 42, false}};
            HashJoinPlan plan{scan(left, "lv"), scan(right, "rv"), key, key, mode};
            require(run(plan, context) == join_oracle(left, right, mode), "a semi or anti join on heavy keys differs");
            require(std::filesystem::is_empty(directory.path()), "a semi or anti join left run files behind");
        }
    }
}

// While a single-key partition pairs its chunk, half the pass's memory stays idle, so a sort above that asks for memory gets some back.
void test_single_key_partition_releases_memory() {
    std::vector<Tuple> left;
    std::vector<Tuple> right;
    for (int i = 0; i < 3000; i++) {
        left.push_back({7, "l" + std::to_string(i)});
    }
    for (int i = 0; i < 300; i++) {
        right.push_back({7, "r" + std::to_string(i) + std::string(60, 'y')});
    }
    rqe::test::TemporaryDirectory directory;
    ExecutionContext context{ExecutionOptions{65536, directory.path(), 42, false}};
    HashJoinPlan plan{scan(left, "lv"), scan(right, "rv"), key, key, MergeJoinMode::Inner};
    auto iterator = plan.make_iterator(context);
    iterator->open();
    Row row;
    while (iterator->next(row) && last_metrics(context).single_key_partitions == 0) {
    }
    require(last_metrics(context).single_key_partitions > 0, "the fixture never reached a single-key partition");
    const std::size_t freed = iterator->release_memory(context.memory().limit_bytes());
    require(freed >= context.memory().limit_bytes() / 4, "a single-key partition held on to the memory a sort above asked for");
    iterator->close();
    row = Row{};
    require(context.memory().used_bytes() == 0, "the released join leaked memory");
    require(std::filesystem::is_empty(directory.path()), "the released join left run files behind");
}

// NULL keys on the build side that outgrow memory move to their own partition file and still come out unmatched.
void test_null_keys_spill() {
    std::vector<Tuple> left = tuples(300, 50, 5, 10, "l", 7);
    std::vector<Tuple> right;
    for (int i = 0; i < 3000; i++) {
        right.push_back({i % 2 == 0 ? std::nullopt : std::optional<std::int64_t>{i % 50},
                         "r" + std::to_string(i) + std::string(60, 'n')});
    }
    for (const auto mode : {MergeJoinMode::RightOuter, MergeJoinMode::FullOuter, MergeJoinMode::RightAnti,
                            MergeJoinMode::Inner}) {
        rqe::test::TemporaryDirectory directory;
        ExecutionContext context{ExecutionOptions{65536, directory.path(), 42, false}};
        HashJoinPlan plan{scan(left, "lv"), scan(right, "rv"), key, key, mode};
        require(run(plan, context) == join_oracle(left, right, mode), "NULL keys were joined or lost");
        require(std::filesystem::is_empty(directory.path()), "NULL-key partition left run files behind");
    }
}

std::vector<std::string> run_merge(std::unique_ptr<Plan> left, std::unique_ptr<Plan> right, const SortKey& left_key,
                                   const SortKey& right_key, MergeJoinMode mode) {
    ExecutionContext context{ExecutionOptions{1024 * 1024, ".", 42, false}};
    MergeJoinPlan plan{std::make_unique<SortPlan>(std::move(left), left_key),
                       std::make_unique<SortPlan>(std::move(right), right_key), left_key, right_key, mode};
    return run(plan, context);
}

// Doubles join as comparisons see them, -0.0 with 0.0 and NaN with NaN, and compound string keys pair column by column, as in the merge join.
void test_matches_merge_join_on_doubles_and_strings() {
    const Schema left_schema{{{"x", DataType::Double, true}, {"s", DataType::String}, {"t", DataType::String}}};
    const Schema right_schema{{{"s", DataType::String}, {"x", DataType::Double, true}, {"n", DataType::Int64}}};
    const double values[] = {0.0, -0.0, std::numeric_limits<double>::quiet_NaN(), -std::numeric_limits<double>::quiet_NaN(),
                             1.5, -2.25, std::numeric_limits<double>::infinity()};
    std::vector<Row> left_rows;
    std::vector<Row> right_rows;
    for (int i = 0; i < 70; i++) {
        const auto x = i % 9 == 0 ? Value::null(DataType::Double) : Value{values[i % 7]};
        const std::string s = std::string(static_cast<std::size_t>(i % 4) * 9, 'a') + std::to_string(i % 3);
        left_rows.push_back(Row{{x, Value{s}, Value{"left" + std::to_string(i)}}});
        right_rows.push_back(Row{{Value{s}, i % 11 == 0 ? Value::null(DataType::Double) : Value{values[(i * 3) % 7]},
                                  Value{std::int64_t{i}}}});
    }
    const SortKey left_key{KeyColumn{0}, KeyColumn{1}};
    const SortKey right_key{KeyColumn{1}, KeyColumn{0}};
    for (const auto mode : join_modes) {
        for (const std::size_t budget : {std::size_t{1024 * 1024}, std::size_t{16384}}) {
            rqe::test::TemporaryDirectory directory;
            ExecutionContext context{ExecutionOptions{budget, directory.path(), 42, false}};
            HashJoinPlan plan{std::make_unique<ScanPlan>(left_schema, left_rows),
                              std::make_unique<ScanPlan>(right_schema, right_rows), left_key, right_key, mode};
            require(run(plan, context) == run_merge(std::make_unique<ScanPlan>(left_schema, left_rows),
                                                   std::make_unique<ScanPlan>(right_schema, right_rows), left_key,
                                                   right_key, mode),
                    "hash join differs from the merge join on double and string keys");
            require(std::filesystem::is_empty(directory.path()), "a hash join on doubles and strings left run files behind");
        }
    }
}

// Releasing memory between rows moves partitions to run files mid-probe, so outer joins carry each build row's earlier match in its file.
// Left keys are unique, so a right row matched before a release is never matched again and only its flag remembers the match.
void test_release_memory_keeps_results() {
    std::vector<Tuple> left;
    for (int i = 0; i < 3000; i++) {
        left.push_back({i % 13 == 0 ? std::nullopt : std::optional<std::int64_t>{(i * 7919) % 3000},
                        "l" + std::to_string(i) + std::string(40, 'x')});
    }
    const auto right = tuples(2500, 3000, 11, 60, "r", 16);
    for (const auto mode : join_modes) {
        rqe::test::TemporaryDirectory directory;
        ExecutionContext context{ExecutionOptions{4 * 1024 * 1024, directory.path(), 42, false}};
        HashJoinPlan plan{scan(left, "lv"), scan(right, "rv"), key, key, mode};
        auto iterator = plan.make_iterator(context);
        iterator->open();
        require(last_metrics(context).spilled_partitions == 0, "the release fixture should fit in memory");
        std::vector<std::string> rows;
        std::size_t released = 0;
        Row row;
        while (iterator->next(row)) {
            rows.push_back(describe(row));
            if (rows.size() % 200 == 0) {
                const std::size_t before = context.memory().remaining_bytes();
                const std::size_t freed = iterator->release_memory(context.memory().limit_bytes());
                require(context.memory().remaining_bytes() - before == freed, "release_memory misreported what it freed");
                released += freed;
            }
        }
        iterator->close();
        row = Row{};
        std::sort(rows.begin(), rows.end());
        require(rows == join_oracle(left, right, mode), "releasing memory mid-join changed the result");
        if (mode == MergeJoinMode::Inner || mode == MergeJoinMode::RightOuter || mode == MergeJoinMode::FullOuter) {
            require(released > 0 && last_metrics(context).spilled_partitions > 0,
                    "releasing memory mid-probe moved no partition to a run file");
        }
        require(context.memory().used_bytes() == 0, "a released join leaked memory");
        require(std::filesystem::is_empty(directory.path()), "a released join left run files behind");
    }
}

void test_hierarchy_of_seeds() {
    // Another seed changes the hashes and so the partitions, but never the result.
    const auto left = tuples(2000, 300, 9, 30, "l", 8);
    const auto right = tuples(2000, 300, 9, 30, "r", 9);
    for (const std::uint64_t seed : {std::uint64_t{1}, std::uint64_t{99}, std::uint64_t{123456789}}) {
        rqe::test::TemporaryDirectory directory;
        ExecutionContext context{ExecutionOptions{32768, directory.path(), seed, false}};
        HashJoinPlan plan{scan(left, "lv"), scan(right, "rv"), key, key, MergeJoinMode::FullOuter};
        require(run(plan, context) == join_oracle(left, right, MergeJoinMode::FullOuter),
                "the hash seed changed the result");
        require(std::filesystem::is_empty(directory.path()), "a seeded hash join left run files behind");
    }
}

void test_validation() {
    require_throws<std::invalid_argument>([&] {
        HashJoinPlan plan{nullptr, scan({}, "rv"), key, key, MergeJoinMode::Inner};
    }, "null child accepted");
    require_throws<std::invalid_argument>([&] {
        HashJoinPlan plan{scan({}, "lv"), scan({}, "rv"), key, SortKey{KeyColumn{0}, KeyColumn{1}}, MergeJoinMode::Inner};
    }, "keys of different lengths accepted");
    require_throws<std::invalid_argument>([&] {
        HashJoinPlan plan{scan({}, "lv"), scan({}, "rv"), key, SortKey{KeyColumn{1}}, MergeJoinMode::Inner};
    }, "keys of different types accepted");
    for (const auto mode : {MergeJoinMode::Intersect, MergeJoinMode::Union, MergeJoinMode::Except}) {
        require_throws<std::invalid_argument>([&] {
            HashJoinPlan plan{scan({}, "lv"), scan({}, "rv"), SortKey{KeyColumn{0}, KeyColumn{1}},
                              SortKey{KeyColumn{0}, KeyColumn{1}}, mode};
        }, "set operation accepted");
    }
}

void test_empty_inputs() {
    const auto rows = tuples(50, 10, 4, 3, "x", 10);
    for (const auto mode : join_modes) {
        ExecutionContext context{ExecutionOptions{1024 * 1024, ".", 42, false}};
        HashJoinPlan no_right{scan(rows, "lv"), scan({}, "rv"), key, key, mode};
        require(run(no_right, context) == join_oracle(rows, {}, mode), "join with an empty right input failed");
        HashJoinPlan no_left{scan({}, "lv"), scan(rows, "rv"), key, key, mode};
        require(run(no_left, context) == join_oracle({}, rows, mode), "join with an empty left input failed");
    }
}

// One row on either side, matched or not, and NULL-keyed, joins as SQL says in memory and when the other side spills.
void test_single_row_inputs() {
    const auto many = tuples(2000, 50, 9, 40, "m", 12);
    for (const Tuple& one : {Tuple{7, "one"}, Tuple{999, "none"}, Tuple{std::nullopt, "null"}}) {
        for (const std::size_t budget : {std::size_t{1 << 20}, std::size_t{32768}}) {
            for (const auto mode : join_modes) {
                rqe::test::TemporaryDirectory directory;
                ExecutionContext context{ExecutionOptions{budget, directory.path(), 42, false}};
                HashJoinPlan left_one{scan({one}, "lv"), scan(many, "rv"), key, key, mode};
                require(run(left_one, context) == join_oracle({one}, many, mode), "a single left row joined wrongly");
                HashJoinPlan right_one{scan(many, "lv"), scan({one}, "rv"), key, key, mode};
                require(run(right_one, context) == join_oracle(many, {one}, mode), "a single right row joined wrongly");
                require(std::filesystem::is_empty(directory.path()), "a join with a single row left run files behind");
            }
        }
    }
}

// Build sides just below and just above what memory holds both join correctly, and only the larger spills.
void test_build_side_at_the_memory_boundary() {
    const auto probe = tuples(400, 300, 0, 20, "p", 13);
    const auto build_of = [](std::size_t count) { return tuples(count, 300, 0, 20, "b", 14); };
    const auto spills = [&](std::size_t count, MergeJoinMode mode) {
        rqe::test::TemporaryDirectory directory;
        ExecutionContext context{ExecutionOptions{65536, directory.path(), 42, false}};
        const auto build = build_of(count);
        HashJoinPlan plan{scan(probe, "lv"), scan(build, "rv"), key, key, mode};
        require(run(plan, context) == join_oracle(probe, build, mode), "a join near the memory boundary differs from the oracle");
        require(std::filesystem::is_empty(directory.path()), "a join near the memory boundary left run files behind");
        return last_metrics(context).spilled_partitions > 0;
    };
    std::size_t fits = 1;
    std::size_t spilled = 4096;
    require(!spills(fits, MergeJoinMode::Inner) && spills(spilled, MergeJoinMode::Inner), "the boundary search has no bracket");
    while (spilled - fits > 1) {
        const std::size_t middle = (fits + spilled) / 2;
        (spills(middle, MergeJoinMode::Inner) ? spilled : fits) = middle;
    }
    for (const auto mode : join_modes) {
        (void)spills(fits, mode);
        (void)spills(spilled, mode);
    }
}

void test_lifecycle() {
    rqe::test::TemporaryDirectory directory;
    ExecutionContext context{ExecutionOptions{32768, directory.path(), 42, false}};
    const auto left = tuples(1500, 200, 7, 30, "l", 11);
    const auto right = tuples(1500, 200, 7, 30, "r", 12);
    auto iterator = [&] {
        HashJoinPlan plan{scan(left, "lv"), scan(right, "rv"), key, key, MergeJoinMode::FullOuter};
        return plan.make_iterator(context);
    }();
    Row row;
    require_throws<std::logic_error>([&] { (void)iterator->next(row); }, "next before open succeeded");
    iterator->open();
    require_throws<std::logic_error>([&] { iterator->open(); }, "double open succeeded");
    require(iterator->next(row) && iterator->next(row), "join produced too few rows");
    // Closing in the middle of a pass discards its partitions, so a new pass starts from the beginning.
    iterator->close();
    require(std::filesystem::is_empty(directory.path()), "closing mid-join left run files behind");
    iterator->open();
    std::vector<std::string> rows;
    while (iterator->next(row)) {
        rows.push_back(describe(row));
    }
    require(!iterator->next(row), "exhausted join produced another row");
    // Exhaustion already frees the join's memory and files, before close.
    std::sort(rows.begin(), rows.end());
    require(rows == join_oracle(left, right, MergeJoinMode::FullOuter), "reopened join produced the wrong rows");
    require(std::filesystem::is_empty(directory.path()), "exhausted join kept run files");
    iterator->close();
    row = Row{};
    require(context.memory().used_bytes() == 0, "join leaked memory across passes");
    require(context.stats().hash_join_metrics.size() == 2, "each open must record its own metrics");
}

void test_failure_requires_close() {
    rqe::test::TemporaryDirectory directory;
    ExecutionContext context{ExecutionOptions{32768, directory.path(), 42, false}};
    const auto left = tuples(1500, 200, 7, 30, "l", 13);
    const auto right = tuples(1500, 200, 7, 30, "r", 14);
    HashJoinPlan plan{std::make_unique<FailingPlan>(scan(left, "lv"), 1000), scan(right, "rv"), key, key,
                      MergeJoinMode::Inner};
    auto iterator = plan.make_iterator(context);
    iterator->open();
    Row row;
    require_throws<std::runtime_error>([&] {
        while (iterator->next(row)) {
        }
    }, "the probe input's failure was lost");
    try {
        (void)iterator->next(row);
        throw std::runtime_error("a further next() succeeded after a failure");
    } catch (const std::logic_error& error) {
        require(std::string{error.what()}.find("must be closed") != std::string::npos,
                "HashJoin continued after a failure");
    }
    iterator->close();
    row = Row{};
    require(context.memory().used_bytes() == 0, "failed join leaked memory");
    require(std::filesystem::is_empty(directory.path()), "failed join left run files behind");
    // A build input that fails inside open leaves nothing behind either.
    HashJoinPlan failing_build{scan(left, "lv"), std::make_unique<FailingPlan>(scan(right, "rv"), 1200), key, key,
                               MergeJoinMode::Inner};
    require_throws<std::runtime_error>([&] { (void)execute(failing_build, context); }, "the build failure was lost");
    require(context.memory().used_bytes() == 0, "failed build leaked memory");
    require(std::filesystem::is_empty(directory.path()), "failed build left run files behind");
}

// An interrupt stops a join that spills, while it probes or while it builds, and its partition files go as it unwinds.
void test_interrupts_remove_spilled_partitions() {
    rqe::test::TemporaryDirectory directory;
    ExecutionContext context{ExecutionOptions{32768, directory.path(), 42, false}};
    const auto left = tuples(1500, 200, 7, 30, "l", 13);
    const auto right = tuples(1500, 200, 7, 30, "r", 14);
    for (const bool building : {false, true}) {
        auto probe = scan(left, "lv");
        auto build = scan(right, "rv");
        if (building) {
            build = std::make_unique<rqe::test::InterruptingPlan>(std::move(build), 1200);
        } else {
            probe = std::make_unique<rqe::test::InterruptingPlan>(std::move(probe), 1000);
        }
        const HashJoinPlan plan{std::move(probe), std::move(build), key, key, MergeJoinMode::Inner};
        auto iterator = plan.make_iterator(context);
        Row row;
        // The rows are read and not kept, so a join that ignored the interrupt would finish instead of running out of memory.
        require_throws<Interrupted>([&] {
            iterator->open();
            while (iterator->next(row)) {
            }
        }, "a spilled join ignored a pending interrupt");
        clear_interrupt();
        iterator->close();
        row = Row{};
        require(context.memory().used_bytes() == 0, "an interrupted join leaked memory");
        require(std::filesystem::is_empty(directory.path()), "an interrupted join left partition files behind");
    }
}

// Rows held in memory can join into far more rows than were read, so the join checks each row it returns for a pending interrupt.
void test_interrupts_stop_joins_held_in_memory() {
    ExecutionContext context{ExecutionOptions{1024 * 1024, ".", 42, false}};
    std::vector<Tuple> same;
    for (int i = 0; i < 100; i++) {
        same.push_back({1, "v" + std::to_string(i)});
    }
    const HashJoinPlan plan{scan(same, "lv"), scan(same, "rv"), key, key, MergeJoinMode::Inner};
    auto iterator = plan.make_iterator(context);
    iterator->open();
    Row row;
    require(iterator->next(row), "the join returned no rows");
    request_interrupt(SIGINT);
    require_throws<Interrupted>([&] { (void)iterator->next(row); }, "a join held in memory ignored a pending interrupt");
    clear_interrupt();
    rqe::test::require_closed_after_failure(*iterator, "HashJoin continued after an interrupt");
    iterator->close();
    row = Row{};
    require(context.memory().used_bytes() == 0, "an interrupted join leaked memory");
}

}

int main() {
    return rqe::test::run_tests({
        {"every join mode matches the oracle", test_every_join_mode_matches_the_oracle},
        {"join schemas", test_join_schemas},
        {"spilled joins match the oracle", test_spilled_joins_match_the_oracle},
        {"recursive partitioning", test_recursive_partitioning},
        {"single-key partitions", test_single_key_partitions},
        {"semi and anti joins on heavy keys", test_semi_and_anti_joins_on_heavy_keys},
        {"single-key partition releases memory", test_single_key_partition_releases_memory},
        {"NULL keys spill", test_null_keys_spill},
        {"matches merge join on doubles and strings", test_matches_merge_join_on_doubles_and_strings},
        {"release memory keeps results", test_release_memory_keeps_results},
        {"seeds never change the result", test_hierarchy_of_seeds},
        {"validation", test_validation},
        {"empty inputs", test_empty_inputs},
        {"single-row inputs", test_single_row_inputs},
        {"build side at the memory boundary", test_build_side_at_the_memory_boundary},
        {"lifecycle", test_lifecycle},
        {"failure requires close", test_failure_requires_close},
        {"interrupts remove spilled partitions", test_interrupts_remove_spilled_partitions},
        {"interrupts stop joins held in memory", test_interrupts_stop_joins_held_in_memory},
    });
}
