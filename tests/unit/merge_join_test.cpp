#include "rqe/operator/merge_join.hpp"
#include "rqe/operator/scan.hpp"
#include "rqe/operator/sort.hpp"
#include "rqe/execution/execution_context.hpp"
#include "rqe/execution/interrupt.hpp"
#include "common/execution_helpers.hpp"
#include "common/file_helpers.hpp"
#include "common/join_tuples.hpp"
#include "common/test_helpers.hpp"

#include <algorithm>
#include <csignal>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace {

using namespace rqe;
using rqe::test::execute;
using rqe::test::describe;
using rqe::test::require;
using rqe::test::require_closed_after_failure;
using rqe::test::to_row;
using rqe::test::Tuple;
using rqe::test::tuple_schema;
using rqe::test::require_throws;

std::unique_ptr<Plan> sorted(const std::vector<Tuple>& tuples, const char* text_name, const SortKey& key) {
    std::vector<Row> rows;
    for (const auto& tuple : tuples) {
        rows.push_back(to_row(tuple));
    }
    return std::make_unique<SortPlan>(std::make_unique<ScanPlan>(tuple_schema(text_name), std::move(rows)), key);
}

bool sql_equal(const Tuple& left, const Tuple& right) {
    return left.key && right.key && *left.key == *right.key;
}

// Independent nested-loop evaluation of every join mode under SQL semantics.
std::vector<std::string> join_oracle(const std::vector<Tuple>& left, const std::vector<Tuple>& right,
                                     MergeJoinMode mode) {
    std::vector<std::string> rows;
    std::vector<bool> right_matched(right.size(), false);
    for (const auto& left_tuple : left) {
        bool matched = false;
        for (std::size_t j = 0; j < right.size(); j++) {
            if (!sql_equal(left_tuple, right[j])) {
                continue;
            }
            matched = true;
            right_matched[j] = true;
            if (mode == MergeJoinMode::Inner || mode == MergeJoinMode::LeftOuter ||
                mode == MergeJoinMode::RightOuter || mode == MergeJoinMode::FullOuter) {
                rows.push_back(describe(left_tuple) + describe(right[j]));
            }
        }
        if (!matched && (mode == MergeJoinMode::LeftOuter || mode == MergeJoinMode::FullOuter)) {
            rows.push_back(describe(left_tuple) + describe(std::nullopt));
        }
        if ((matched && mode == MergeJoinMode::LeftSemi) || (!matched && mode == MergeJoinMode::LeftAnti)) {
            rows.push_back(describe(left_tuple));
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

// Set operations treat NULLs as equal and return distinct rows.
std::vector<std::string> set_oracle(const std::vector<Tuple>& left, const std::vector<Tuple>& right,
                                    MergeJoinMode mode) {
    std::vector<std::string> left_rows;
    std::vector<std::string> right_rows;
    for (const auto& tuple : left) {
        left_rows.push_back(describe(tuple));
    }
    for (const auto& tuple : right) {
        right_rows.push_back(describe(tuple));
    }
    for (auto* rows : {&left_rows, &right_rows}) {
        std::sort(rows->begin(), rows->end());
        rows->erase(std::unique(rows->begin(), rows->end()), rows->end());
    }
    std::vector<std::string> result;
    if (mode == MergeJoinMode::Intersect) {
        std::set_intersection(left_rows.begin(), left_rows.end(), right_rows.begin(), right_rows.end(),
                              std::back_inserter(result));
    } else if (mode == MergeJoinMode::Union) {
        std::set_union(left_rows.begin(), left_rows.end(), right_rows.begin(), right_rows.end(),
                       std::back_inserter(result));
    } else {
        std::set_difference(left_rows.begin(), left_rows.end(), right_rows.begin(), right_rows.end(),
                            std::back_inserter(result));
    }
    return result;
}

// Streams the join, so a result larger than the budget never sits in it, and returns its rows in a canonical order.
std::vector<std::string> run(const MergeJoinPlan& plan, ExecutionContext& context) {
    std::vector<std::string> rows;
    auto iterator = plan.make_iterator(context);
    iterator->open();
    Row row;
    while (iterator->next(row)) {
        rows.push_back(describe(row));
    }
    iterator->close();
    std::sort(rows.begin(), rows.end());
    return rows;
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

const std::vector<MergeJoinMode> join_modes{
    MergeJoinMode::Inner, MergeJoinMode::LeftOuter, MergeJoinMode::RightOuter, MergeJoinMode::FullOuter,
    MergeJoinMode::LeftSemi, MergeJoinMode::RightSemi, MergeJoinMode::LeftAnti, MergeJoinMode::RightAnti,
};

void test_every_join_mode_matches_the_oracle() {
    for (const auto null_order : {NullOrder::Last, NullOrder::First}) {
        for (const auto direction : {SortDirection::Ascending, SortDirection::Descending}) {
            const SortKey key{KeyColumn{0, direction, null_order}};
            for (const auto mode : join_modes) {
                ExecutionContext context{ExecutionOptions{1024 * 1024, ".", 42, false}};
                MergeJoinPlan plan{sorted(left_tuples(), "lv", key), sorted(right_tuples(), "rv", key), key, key, mode};
                require(run(plan, context) == join_oracle(left_tuples(), right_tuples(), mode),
                        "merge join result differs from the nested-loop oracle");
                require(context.memory().used_bytes() == 0, "merge join leaked memory");
            }
        }
    }
}

void test_join_schemas() {
    const SortKey key{KeyColumn{0}};
    MergeJoinPlan inner{sorted({}, "lv", key), sorted({}, "rv", key), key, key, MergeJoinMode::Inner};
    require(inner.schema().column_count() == 4 && !inner.schema().column(1).nullable &&
            !inner.schema().column(3).nullable, "inner join must keep both schemas unchanged");
    MergeJoinPlan left{sorted({}, "lv", key), sorted({}, "rv", key), key, key, MergeJoinMode::LeftOuter};
    require(!left.schema().column(1).nullable && left.schema().column(3).nullable,
            "left outer join must make only the right side nullable");
    MergeJoinPlan full{sorted({}, "lv", key), sorted({}, "rv", key), key, key, MergeJoinMode::FullOuter};
    require(full.schema().column(1).nullable && full.schema().column(3).nullable,
            "full outer join must make both sides nullable");
    MergeJoinPlan semi{sorted({}, "lv", key), sorted({}, "rv", key), key, key, MergeJoinMode::RightSemi};
    require(semi.schema().column_count() == 2 && semi.schema().column(1).name == "rv",
            "right semi join must return the right schema");
}

void test_set_operations_match_the_oracle() {
    std::vector<Tuple> left;
    std::vector<Tuple> right;
    for (int i = 0; i < 30; i++) {
        left.push_back({i % 5 == 0 ? std::nullopt : std::optional<std::int64_t>{i % 4}, "x" + std::to_string(i % 3)});
    }
    for (int i = 0; i < 25; i++) {
        right.push_back({i % 6 == 0 ? std::nullopt : std::optional<std::int64_t>{i % 5}, "x" + std::to_string(i % 2)});
    }
    const SortKey key{KeyColumn{0}, KeyColumn{1}};
    for (const auto mode : {MergeJoinMode::Intersect, MergeJoinMode::Union, MergeJoinMode::Except}) {
        ExecutionContext context{ExecutionOptions{1024 * 1024, ".", 42, false}};
        MergeJoinPlan plan{sorted(left, "v", key), sorted(right, "v", key), key, key, mode};
        require(run(plan, context) == set_oracle(left, right, mode), "set operation differs from the oracle");
    }
    // Empty inputs on either side.
    ExecutionContext context{ExecutionOptions{1024 * 1024, ".", 42, false}};
    MergeJoinPlan union_with_empty{sorted(left, "v", key), sorted({}, "v", key), key, key, MergeJoinMode::Union};
    require(run(union_with_empty, context) == set_oracle(left, {}, MergeJoinMode::Union), "union with empty input failed");
    MergeJoinPlan intersect_empty{sorted({}, "v", key), sorted(right, "v", key), key, key, MergeJoinMode::Intersect};
    require(run(intersect_empty, context).empty(), "intersection with empty input produced rows");
}

void test_output_follows_key_order() {
    ExecutionContext context{ExecutionOptions{1024 * 1024, ".", 42, false}};
    const SortKey key{KeyColumn{0}};
    MergeJoinPlan plan{sorted(left_tuples(), "lv", key), sorted(right_tuples(), "rv", key), key, key,
                       MergeJoinMode::FullOuter};
    const auto rows = execute(plan, context);
    // A full outer row's key comes from whichever side is present, and NULL keys sort last.
    auto key_of = [](const Row& row) -> std::optional<std::int64_t> {
        for (const std::size_t column : {std::size_t{0}, std::size_t{2}}) {
            if (!row.value(column).is_null()) {
                return std::get<std::int64_t>(row.value(column).storage());
            }
        }
        return std::nullopt;
    };
    for (std::size_t i = 1; i < rows.size(); i++) {
        const auto previous = key_of(rows[i - 1]);
        const auto current = key_of(rows[i]);
        require(!previous || !current || *previous <= *current, "full outer join output is out of key order");
        require(previous || !current, "NULL keys must follow every non-NULL key");
    }
}

void test_many_to_many_group_spills_within_budget() {
    // A 300-row right group of 120-byte payloads cannot stay in a 32 KiB budget, so it is replayed from a run for each of 50 left rows.
    rqe::test::TemporaryDirectory directory;
    std::vector<Tuple> left;
    std::vector<Tuple> right;
    for (int i = 0; i < 50; i++) {
        left.push_back({1, "l" + std::to_string(i)});
    }
    for (int i = 0; i < 300; i++) {
        right.push_back({1, std::string(120, 'r') + std::to_string(i)});
    }
    right.push_back({2, "unmatched"});
    const SortKey key{KeyColumn{0}};
    MergeJoinPlan plan{sorted(left, "lv", key), sorted(right, "rv", key), key, key, MergeJoinMode::LeftOuter};
    ExecutionContext context{ExecutionOptions{32768, directory.path(), 42, false}};
    auto iterator = plan.make_iterator(context);
    iterator->open();
    Row row;
    std::size_t rows = 0;
    while (iterator->next(row)) {
        require(!row.value(2).is_null(), "every left row has 300 partners");
        rows++;
    }
    iterator->close();
    row = Row{};
    require(rows == 50 * 300, "spilled group lost or duplicated pairs");
    require(context.stats().bytes_written > 0, "the oversized group did not spill");
    require(context.memory().peak_bytes() <= 32768, "spilled merge join exceeded its budget");
    require(context.memory().used_bytes() == 0, "spilled merge join leaked memory");
    require(std::filesystem::is_empty(directory.path()), "spilled merge join left run files behind");
}

// One row facing a group of many on the other side, in either direction, pairs with each of them once, in memory and spilled.
void test_one_row_against_many() {
    std::vector<Tuple> many;
    for (int i = 0; i < 400; i++) {
        many.push_back({i < 300 ? 5 : 6 + i % 3, std::string(100, 'm') + std::to_string(i)});
    }
    const SortKey key{KeyColumn{0}};
    for (const Tuple& one : {Tuple{5, "one"}, Tuple{4, "none"}, Tuple{std::nullopt, "null"}}) {
        for (const std::size_t budget : {std::size_t{1 << 20}, std::size_t{32768}}) {
            for (const auto mode : join_modes) {
                rqe::test::TemporaryDirectory directory;
                ExecutionContext context{ExecutionOptions{budget, directory.path(), 42, false}};
                MergeJoinPlan one_by_many{sorted({one}, "lv", key), sorted(many, "rv", key), key, key, mode};
                require(run(one_by_many, context) == join_oracle({one}, many, mode), "one row against many joined wrongly");
                MergeJoinPlan many_by_one{sorted(many, "lv", key), sorted({one}, "rv", key), key, key, mode};
                require(run(many_by_one, context) == join_oracle(many, {one}, mode), "many rows against one joined wrongly");
                require(context.memory().used_bytes() == 0 && std::filesystem::is_empty(directory.path()),
                        "a one-to-many join leaked memory or run files");
            }
        }
    }
}

// With an eighth of the budget and a little more free, as when sorts and an output buffer hold the rest, small key groups stay in memory.
// Reserving full-size spill buffers ahead used to send each of these two-row groups to its own run file.
void test_small_groups_stay_in_memory_when_memory_is_short() {
    rqe::test::TemporaryDirectory directory;
    std::vector<Tuple> left;
    std::vector<Tuple> right;
    for (int i = 0; i < 200; i++) {
        left.push_back({i % 100, "l" + std::to_string(i)});
        right.push_back({i % 100, "r" + std::to_string(i)});
    }
    const SortKey key{KeyColumn{0}};
    MergeJoinPlan plan{sorted(left, "lv", key), sorted(right, "rv", key), key, key, MergeJoinMode::Inner};
    ExecutionContext context{ExecutionOptions{1024 * 1024, directory.path(), 42, false}};
    const std::size_t limit = context.memory().limit_bytes();
    auto held_elsewhere = context.memory().reserve(limit - limit / 8 - 100 * 1024);
    auto iterator = plan.make_iterator(context);
    iterator->open();
    Row row;
    std::size_t rows = 0;
    while (iterator->next(row)) {
        rows++;
    }
    iterator->close();
    row = Row{};
    require(rows == 400, "the join lost or duplicated pairs");
    require(context.stats().bytes_written == 0, "small key groups were written to run files while they fit in memory");
    held_elsewhere.reset();
    require(context.memory().used_bytes() == 0 && std::filesystem::is_empty(directory.path()),
            "the join leaked memory or run files");
}

void test_unsorted_input_is_rejected() {
    ExecutionContext context{ExecutionOptions{1024 * 1024, ".", 42, false}};
    const SortKey key{KeyColumn{0}};
    auto unsorted = std::make_unique<ScanPlan>(tuple_schema("lv"), std::vector<Row>{to_row({3, "a"}), to_row({1, "b"})});
    MergeJoinPlan plan{std::move(unsorted), sorted({{1, "x"}, {3, "y"}}, "rv", key), key, key, MergeJoinMode::Inner};
    require_throws<std::logic_error>([&] { (void)execute(plan, context); }, "unsorted left input was accepted");
    require(context.memory().used_bytes() == 0, "rejected join leaked memory");
}

// After a failure the iterator must refuse to continue until it is closed, rather than emit rows from partial state.
void test_failure_requires_close() {
    ExecutionContext context{ExecutionOptions{1024 * 1024, ".", 42, false}};
    const SortKey key{KeyColumn{0}};
    auto unsorted = std::make_unique<ScanPlan>(tuple_schema("lv"), std::vector<Row>{to_row({2, "a"}), to_row({1, "b"}),
                                                                             to_row({3, "c"})});
    MergeJoinPlan plan{std::move(unsorted), sorted({{3, "x"}}, "rv", key), key, key, MergeJoinMode::FullOuter};
    auto iterator = plan.make_iterator(context);
    iterator->open();
    Row row;
    // Taking the first left row pulls the second, which goes backwards.
    require_throws<std::logic_error>([&] { (void)iterator->next(row); }, "unsorted left input was accepted");
    require_closed_after_failure(*iterator, "MergeJoin continued after a failure");
    iterator->close();
    row = Row{};
    require(context.memory().used_bytes() == 0, "failed join leaked memory");
}

// Rows held in memory can join into far more rows than were read, so the join checks each row it returns for a pending interrupt.
void test_interrupts_stop_joins_held_in_memory() {
    ExecutionContext context{ExecutionOptions{1024 * 1024, ".", 42, false}};
    std::vector<Tuple> same;
    for (int i = 0; i < 100; i++) {
        same.push_back({1, "v" + std::to_string(i)});
    }
    const SortKey key{KeyColumn{0}};
    const MergeJoinPlan plan{sorted(same, "lv", key), sorted(same, "rv", key), key, key, MergeJoinMode::Inner};
    auto iterator = plan.make_iterator(context);
    iterator->open();
    Row row;
    require(iterator->next(row), "the join returned no rows");
    request_interrupt(SIGINT);
    require_throws<Interrupted>([&] { (void)iterator->next(row); }, "a join held in memory ignored a pending interrupt");
    clear_interrupt();
    rqe::test::require_closed_after_failure(*iterator, "MergeJoin continued after an interrupt");
    iterator->close();
    row = Row{};
    require(context.memory().used_bytes() == 0, "an interrupted join leaked memory");
}

void test_validation() {
    const SortKey key{KeyColumn{0}};
    require_throws<std::invalid_argument>([&] {
        MergeJoinPlan plan{nullptr, sorted({}, "rv", key), key, key, MergeJoinMode::Inner};
    }, "null child accepted");
    require_throws<std::invalid_argument>([&] {
        MergeJoinPlan plan{sorted({}, "lv", key), sorted({}, "rv", key), key, SortKey{KeyColumn{0}, KeyColumn{1}},
                           MergeJoinMode::Inner};
    }, "keys of different lengths accepted");
    require_throws<std::invalid_argument>([&] {
        MergeJoinPlan plan{sorted({}, "lv", key), sorted({}, "rv", key), key, SortKey{KeyColumn{1}},
                           MergeJoinMode::Inner};
    }, "keys of different types accepted");
    require_throws<std::invalid_argument>([&] {
        MergeJoinPlan plan{sorted({}, "lv", key), sorted({}, "rv", key), key,
                           SortKey{KeyColumn{0, SortDirection::Descending}}, MergeJoinMode::Inner};
    }, "keys with different directions accepted");
    require_throws<std::invalid_argument>([&] {
        MergeJoinPlan plan{sorted({}, "lv", key), sorted({}, "rv", key), key, key, MergeJoinMode::Union};
    }, "set operation keyed on part of the row accepted");
    // Inputs of different widths are reported as such, not as keys of different lengths.
    try {
        const Schema narrow{{{"k", DataType::Int64, true}}};
        MergeJoinPlan plan{sorted({}, "lv", SortKey{KeyColumn{0}, KeyColumn{1}}),
                           std::make_unique<ScanPlan>(narrow, std::vector<Row>{}), SortKey{KeyColumn{0}, KeyColumn{1}}, key,
                           MergeJoinMode::Union};
        throw std::runtime_error("a union of inputs with different widths was accepted");
    } catch (const std::invalid_argument& error) {
        require(std::string{error.what()}.find("same number of columns") != std::string::npos,
                "a union of inputs with different widths was rejected for the wrong reason");
    }
}

void test_lifecycle() {
    ExecutionContext context{ExecutionOptions{1024 * 1024, ".", 42, false}};
    const SortKey key{KeyColumn{0}};
    auto iterator = [&] {
        MergeJoinPlan plan{sorted(left_tuples(), "lv", key), sorted(right_tuples(), "rv", key), key, key,
                           MergeJoinMode::Inner};
        return plan.make_iterator(context);
    }();
    Row row;
    require_throws<std::logic_error>([&] { (void)iterator->next(row); }, "next before open succeeded");
    iterator->open();
    require_throws<std::logic_error>([&] { iterator->open(); }, "double open succeeded");
    require(iterator->next(row) && iterator->next(row), "join produced too few rows");
    // Closing in the middle of a group must discard it, so a new pass starts from the beginning.
    iterator->close();
    iterator->open();
    std::size_t rows = 0;
    while (iterator->next(row)) {
        rows++;
    }
    require(!iterator->next(row), "exhausted join produced another row");
    require(rows == join_oracle(left_tuples(), right_tuples(), MergeJoinMode::Inner).size(),
            "reopened join produced the wrong number of rows");
    iterator->close();
    row = Row{};
    require(context.memory().used_bytes() == 0, "join leaked memory across passes");
}

}

int main() {
    return rqe::test::run_tests({
        {"every join mode matches the oracle", test_every_join_mode_matches_the_oracle},
        {"join schemas", test_join_schemas},
        {"set operations match the oracle", test_set_operations_match_the_oracle},
        {"output follows key order", test_output_follows_key_order},
        {"many-to-many group spills within budget", test_many_to_many_group_spills_within_budget},
        {"one row against many", test_one_row_against_many},
        {"small groups stay in memory when memory is short", test_small_groups_stay_in_memory_when_memory_is_short},
        {"unsorted input is rejected", test_unsorted_input_is_rejected},
        {"failure requires close", test_failure_requires_close},
        {"interrupts stop joins held in memory", test_interrupts_stop_joins_held_in_memory},
        {"validation", test_validation},
        {"lifecycle", test_lifecycle},
    });
}
