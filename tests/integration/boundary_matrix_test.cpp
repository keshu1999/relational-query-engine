#include "generated_relation.hpp"
#include "query_plans.hpp"
#include "witnessing.hpp"

#include "rqe/execution/budget_allocator.hpp"
#include "rqe/operator/in_stream.hpp"
#include "rqe/operator/merge_join.hpp"
#include "rqe/operator/scan.hpp"
#include "rqe/operator/sort.hpp"
#include "common/file_helpers.hpp"
#include "common/test_helpers.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

// Runs every operator through its witnesses over boundary inputs and checks each result against an independent oracle.
// Sizes cover small fixed sizes and, per key distribution, the largest in-memory input, one row on either side, and the single-merge boundary.

namespace {

using namespace rqe;
using namespace rqe::queries;
using rqe::test::require;

constexpr std::size_t budget = 65536;

enum class Shape { Random, Ascending, Descending, Duplicates, Constant, Nulls };

constexpr std::array shapes{Shape::Random, Shape::Ascending, Shape::Descending,
                            Shape::Duplicates, Shape::Constant, Shape::Nulls};

const char* shape_name(Shape shape) {
    switch (shape) {
        case Shape::Random: return "random";
        case Shape::Ascending: return "ascending";
        case Shape::Descending: return "descending";
        case Shape::Duplicates: return "duplicates";
        case Shape::Constant: return "constant";
        case Shape::Nulls: return "nulls";
    }
    return "unknown";
}

std::uint64_t mix(std::uint64_t value) {
    value += 0x9e3779b97f4a7c15ULL;
    value = (value ^ (value >> 30)) * 0xbf58476d1ce4e5b9ULL;
    value = (value ^ (value >> 27)) * 0x94d049bb133111ebULL;
    return value ^ (value >> 31);
}

// k1 follows the shape, k2 takes three values or NULL, seq is the input position, and payloads vary in length.
struct Tuple {
    std::optional<std::int64_t> k1;
    std::optional<std::string> k2;
    std::int64_t seq = 0;
    std::string payload;
};

// The salt gives a join's two sides different rows over overlapping key values.
Tuple make_tuple(Shape shape, std::uint64_t i, std::uint64_t rows, std::uint64_t salt) {
    const std::uint64_t hash = mix(i ^ salt);
    Tuple tuple;
    switch (shape) {
        case Shape::Random:
            tuple.k1 = static_cast<std::int64_t>(hash % (2 * rows + 1));
            break;
        case Shape::Ascending:
            tuple.k1 = static_cast<std::int64_t>(i);
            break;
        case Shape::Descending:
            tuple.k1 = static_cast<std::int64_t>(rows - 1 - i);
            break;
        case Shape::Duplicates:
            tuple.k1 = static_cast<std::int64_t>(hash % 7);
            break;
        case Shape::Constant:
            tuple.k1 = 5;
            break;
        case Shape::Nulls:
            if (hash % 3 != 0) {
                tuple.k1 = static_cast<std::int64_t>(hash % 11);
            }
            break;
    }
    if (hash % 5 != 4) {
        tuple.k2 = std::string(1, static_cast<char>('a' + (hash >> 8) % 3));
    }
    tuple.seq = static_cast<std::int64_t>(i);
    tuple.payload = std::string(8 + (hash >> 16) % 24, static_cast<char>('a' + i % 26));
    return tuple;
}

std::vector<Tuple> make_tuples(Shape shape, std::uint64_t rows, std::uint64_t salt) {
    std::vector<Tuple> tuples;
    for (std::uint64_t i = 0; i < rows; i++) {
        tuples.push_back(make_tuple(shape, i, rows, salt));
    }
    return tuples;
}

Schema full_schema() {
    return Schema{{{"k1", DataType::Int64, true}, {"k2", DataType::String, true},
                   {"seq", DataType::Int64}, {"payload", DataType::String}}};
}

// Set operations need keys covering every column, so their inputs hold only the key columns.
Schema key_schema(bool compound) {
    std::vector<Column> columns{{"k1", DataType::Int64, true}};
    if (compound) {
        columns.emplace_back("k2", DataType::String, true);
    }
    return Schema{std::move(columns)};
}

Value int_value(const std::optional<std::int64_t>& value) {
    return value ? Value{*value} : Value::null(DataType::Int64);
}

Value text_value(const std::optional<std::string>& value, MemoryBudget& memory) {
    return value ? Value{*value, memory} : Value::null(DataType::String);
}

std::unique_ptr<Plan> relation(Shape shape, std::uint64_t rows, std::uint64_t salt) {
    return std::make_unique<GeneratedRelationPlan>(full_schema(), rows,
                                                   [=](std::uint64_t i, MemoryBudget& memory) {
        const auto tuple = make_tuple(shape, i, rows, salt);
        RowStorage values{BudgetAllocator<Value>{memory}};
        values.reserve(4);
        values.push_back(int_value(tuple.k1));
        values.push_back(text_value(tuple.k2, memory));
        values.emplace_back(tuple.seq);
        values.emplace_back(tuple.payload, memory);
        return Row::from_storage(std::move(values));
    });
}

std::unique_ptr<Plan> key_relation(Shape shape, std::uint64_t rows, std::uint64_t salt, bool compound) {
    return std::make_unique<GeneratedRelationPlan>(key_schema(compound), rows,
                                                   [=](std::uint64_t i, MemoryBudget& memory) {
        const auto tuple = make_tuple(shape, i, rows, salt);
        RowStorage values{BudgetAllocator<Value>{memory}};
        values.reserve(2);
        values.push_back(int_value(tuple.k1));
        if (compound) {
            values.push_back(text_value(tuple.k2, memory));
        }
        return Row::from_storage(std::move(values));
    });
}

// The compound key mixes directions and NULL placements: k1 ascending with NULLs first, then k2 descending with NULLs last.
SortKey make_key(bool compound) {
    if (!compound) {
        return SortKey{KeyColumn{0}};
    }
    return SortKey{KeyColumn{0, SortDirection::Ascending, NullOrder::First},
                   KeyColumn{1, SortDirection::Descending, NullOrder::Last}};
}

template <typename T>
int compare_field(const std::optional<T>& left, const std::optional<T>& right, const KeyColumn& column) {
    if (!left || !right) {
        if (!left && !right) {
            return 0;
        }
        const int result = !left ? -1 : 1;
        return column.null_order == NullOrder::First ? result : -result;
    }
    const int result = *left < *right ? -1 : (*right < *left ? 1 : 0);
    return column.direction == SortDirection::Ascending ? result : -result;
}

int compare_keys(const Tuple& left, const Tuple& right, const SortKey& key) {
    for (const auto& column : key) {
        const int result = column.index == 0 ? compare_field(left.k1, right.k1, column)
                                             : compare_field(left.k2, right.k2, column);
        if (result != 0) {
            return result;
        }
    }
    return 0;
}

// SQL equality: every key column is non-NULL and equal on both sides.
bool sql_equal(const Tuple& left, const Tuple& right, const SortKey& key) {
    for (const auto& column : key) {
        const bool equal = column.index == 0 ? (left.k1 && right.k1 && *left.k1 == *right.k1)
                                             : (left.k2 && right.k2 && *left.k2 == *right.k2);
        if (!equal) {
            return false;
        }
    }
    return true;
}

std::string field(const std::optional<std::int64_t>& value) {
    return value ? std::to_string(*value) : "NULL";
}

std::string field(const std::optional<std::string>& value) {
    return value ? *value : "NULL";
}

std::string number(double value) {
    std::ostringstream text;
    text << std::setprecision(17) << value;
    return text.str();
}

std::string text(const Tuple& tuple) {
    return field(tuple.k1) + '|' + field(tuple.k2) + '|' + std::to_string(tuple.seq) + '|' + tuple.payload;
}

std::string key_text(const Tuple& tuple, bool compound) {
    return compound ? field(tuple.k1) + '|' + field(tuple.k2) : field(tuple.k1);
}

std::string text(const Value& value) {
    if (value.is_null()) {
        return "NULL";
    }
    if (const auto* integer = std::get_if<std::int64_t>(&value.storage())) {
        return std::to_string(*integer);
    }
    if (const auto* string = std::get_if<ValueString>(&value.storage())) {
        return std::string{string->data(), string->size()};
    }
    if (const auto* real = std::get_if<double>(&value.storage())) {
        return number(*real);
    }
    return std::get<bool>(value.storage()) ? "true" : "false";
}

std::string text(const Row& row) {
    std::string line;
    for (std::size_t i = 0; i < row.column_count(); i++) {
        line += (i == 0 ? "" : "|") + text(row.value(i));
    }
    return line;
}

struct Outcome {
    std::vector<std::string> rows;
    std::vector<SortMetrics> sorts;
    std::uint64_t bytes_written = 0;
};

// Drains a witnessed plan under the budget and checks that it stayed within it and left nothing behind.
Outcome execute(const Plan& plan, const std::filesystem::path& directory) {
    ExecutionContext context{ExecutionOptions{budget, directory, 42, false}};
    Outcome outcome;
    {
        auto iterator = plan.make_iterator(context);
        iterator->open();
        Row row;
        while (iterator->next(row)) {
            outcome.rows.push_back(text(row));
        }
        iterator->close();
    }
    require(context.memory().peak_bytes() <= budget, "the plan exceeded its memory budget");
    require(context.memory().used_bytes() == 0, "the plan leaked memory");
    require(std::filesystem::is_empty(directory), "the plan left run files behind");
    outcome.sorts = context.stats().sort_metrics;
    outcome.bytes_written = context.stats().bytes_written;
    return outcome;
}

std::vector<std::string> sorted(std::vector<std::string> rows) {
    std::sort(rows.begin(), rows.end());
    return rows;
}

std::size_t cases = 0;

// Names the failing case, because one test function covers hundreds of them.
void check_case(const std::string& name, const std::function<void()>& body) {
    cases++;
    try {
        body();
    } catch (const std::exception& error) {
        throw std::runtime_error(name + ": " + error.what());
    }
}

QueryOptions witnessed() {
    QueryOptions options;
    options.witness_filter_bits = 1024;
    return options;
}

std::unique_ptr<Plan> plain_sort(Shape shape, std::uint64_t rows, const SortKey& key) {
    return witnessed_sort(relation(shape, rows, 0), witnessed(), key);
}

// Largest row count for which the predicate holds, given that it holds for low and fails somewhere below the cap.
std::uint64_t largest_holding(std::uint64_t low, const std::function<bool(std::uint64_t)>& holds) {
    std::uint64_t high = low;
    while (holds(2 * high)) {
        high *= 2;
        require(high < 1'000'000, "boundary search found no limit");
    }
    std::uint64_t failing = 2 * high;
    while (failing - high > 1) {
        const std::uint64_t middle = high + (failing - high) / 2;
        if (holds(middle)) {
            high = middle;
        } else {
            failing = middle;
        }
    }
    return high;
}

// The same search below a cap, or nothing when the predicate still holds at the cap.
std::optional<std::uint64_t> largest_within(std::uint64_t cap, const std::function<bool(std::uint64_t)>& holds) {
    if (holds(cap)) {
        return std::nullopt;
    }
    std::uint64_t high = 1;
    std::uint64_t failing = cap;
    while (failing - high > 1) {
        const std::uint64_t middle = high + (failing - high) / 2;
        if (holds(middle)) {
            high = middle;
        } else {
            failing = middle;
        }
    }
    return high;
}

// Keys that arrive already in order, so the sort's runs form one chain read as a single merge input.
// A constant first column with a varying second column is not in order on the compound key.
bool presorted(Shape shape, bool compound) {
    return shape == Shape::Ascending || shape == Shape::Descending || (shape == Shape::Constant && !compound);
}

struct Boundaries {
    std::uint64_t fit = 0;
    // The largest input merged in one step, or for presorted keys, which never need a second pass, the largest size checked.
    std::uint64_t single_merge = 0;
};

// The largest input a plain sort keeps in memory and the largest it merges in one step under the budget, for one key form.
// Each shape and key form is searched once, since its boundaries do not depend on the directory.
Boundaries find_boundaries(Shape shape, bool compound, const std::filesystem::path& directory) {
    static std::map<std::pair<Shape, bool>, Boundaries> found;
    if (const auto known = found.find({shape, compound}); known != found.end()) {
        return known->second;
    }
    const SortKey key = make_key(compound);
    Boundaries& boundaries = found[{shape, compound}];
    boundaries.fit = largest_holding(1, [&](std::uint64_t rows) {
        return execute(*plain_sort(shape, rows, key), directory).sorts.back().initial_run_count == 0;
    });
    if (presorted(shape, compound)) {
        boundaries.single_merge = 8 * boundaries.fit;
        return boundaries;
    }
    boundaries.single_merge = largest_holding(boundaries.fit + 1, [&](std::uint64_t rows) {
        return execute(*plain_sort(shape, rows, key), directory).sorts.back().intermediate_merge_count == 0;
    });
    return boundaries;
}

std::vector<std::uint64_t> matrix_sizes(const Boundaries& boundaries) {
    std::vector<std::uint64_t> sizes{0, 1, 2, 3, 7, 10, 29, 100, 576, 1000, boundaries.fit - 1, boundaries.fit,
                                     boundaries.fit + 1, boundaries.single_merge, boundaries.single_merge + 1};
    std::sort(sizes.begin(), sizes.end());
    sizes.erase(std::unique(sizes.begin(), sizes.end()), sizes.end());
    return sizes;
}

std::vector<Tuple> stable_sorted(std::vector<Tuple> tuples, const SortKey& key) {
    std::stable_sort(tuples.begin(), tuples.end(),
                     [&](const Tuple& left, const Tuple& right) { return compare_keys(left, right, key) < 0; });
    return tuples;
}

// Splits key-sorted tuples into runs of tied keys, which are the groups and distinct keys.
std::vector<std::vector<Tuple>> key_groups(const std::vector<Tuple>& sorted_tuples, const SortKey& key) {
    std::vector<std::vector<Tuple>> groups;
    for (const auto& tuple : sorted_tuples) {
        if (groups.empty() || compare_keys(groups.back().front(), tuple, key) != 0) {
            groups.emplace_back();
        }
        groups.back().push_back(tuple);
    }
    return groups;
}

const std::vector<Aggregate> aggregates{
    Aggregate::count_rows("n"), Aggregate::count(1, "k2_count"), Aggregate::sum(2, "seq_sum"),
    Aggregate::min(3, "payload_min"), Aggregate::max(2, "seq_max"), Aggregate::average(2, "seq_avg")};

std::string group_text(const std::vector<Tuple>& group, bool compound);

std::vector<std::string> grouping_oracle(Shape shape, std::uint64_t rows, const SortKey& key, bool distinct) {
    std::vector<std::string> expected;
    for (const auto& group : key_groups(stable_sorted(make_tuples(shape, rows, 0), key), key)) {
        expected.push_back(distinct ? text(group.front()) : group_text(group, key.size() > 1));
    }
    return expected;
}

std::string group_text(const std::vector<Tuple>& group, bool compound) {
    std::int64_t k2_count = 0;
    std::int64_t sum = 0;
    std::int64_t maximum = group.front().seq;
    std::string minimum = group.front().payload;
    for (const auto& tuple : group) {
        k2_count += tuple.k2 ? 1 : 0;
        sum += tuple.seq;
        maximum = std::max(maximum, tuple.seq);
        minimum = std::min(minimum, tuple.payload);
    }
    const auto count = static_cast<std::int64_t>(group.size());
    return key_text(group.front(), compound) + '|' + std::to_string(count) + '|' + std::to_string(k2_count) + '|' +
           std::to_string(sum) + '|' + minimum + '|' + std::to_string(maximum) + '|' +
           number(static_cast<double>(sum) / static_cast<double>(count));
}

void test_sort_distinct_and_grouping() {
    rqe::test::TemporaryDirectory directory;
    const auto options = witnessed();
    for (const auto shape : shapes) {
        for (const bool compound : {false, true}) {
            const auto boundaries = find_boundaries(shape, compound, directory.path());
            std::cout << shape_name(shape) << (compound ? " compound" : " single") << ": in memory up to " << boundaries.fit
                      << " rows, " << (presorted(shape, compound) ? "one chained merge input checked up to " : "one merge step up to ")
                      << boundaries.single_merge << " rows\n";
            for (const auto rows : matrix_sizes(boundaries)) {
                const SortKey key = make_key(compound);
                const auto input = stable_sorted(make_tuples(shape, rows, 0), key);
                const auto groups = key_groups(input, key);
                std::vector<std::string> expected_sort;
                for (const auto& tuple : input) {
                    expected_sort.push_back(text(tuple));
                }
                std::vector<std::string> expected_distinct;
                std::vector<std::string> expected_groups;
                for (const auto& group : groups) {
                    expected_distinct.push_back(text(group.front()));
                    expected_groups.push_back(group_text(group, compound));
                }
                const std::string name = std::string{shape_name(shape)} + (compound ? " compound " : " single ") +
                                         std::to_string(rows) + " rows";

                check_case("Sort " + name, [&] {
                    const auto outcome = execute(*plain_sort(shape, rows, key), directory.path());
                    require(outcome.rows == expected_sort, "sorted rows or their tie order differ from the oracle");
                    const auto& metrics = outcome.sorts.back();
                    if (rows == boundaries.fit) {
                        require(metrics.initial_run_count == 0, "input equal to memory spilled");
                    }
                    if (rows == boundaries.fit + 1) {
                        require(metrics.initial_run_count > 0, "input just larger than memory did not spill");
                    }
                    if (rows == boundaries.single_merge) {
                        require(metrics.intermediate_merge_count == 0, "input within one merge step merged twice");
                    }
                    if (rows == boundaries.single_merge + 1 && !presorted(shape, compound)) {
                        require(metrics.intermediate_merge_count > 0, "input beyond one merge step merged once");
                    }
                    if (presorted(shape, compound)) {
                        require(metrics.intermediate_merge_count == 0 && metrics.final_fan_in <= 1,
                                "presorted runs were merged instead of read as one chain");
                    }
                });
                check_case("Sort distinct " + name, [&] {
                    const auto plan = witnessed_in_sort(relation(shape, rows, 0), options, key, Grouping::distinct());
                    require(execute(*plan, directory.path()).rows == expected_distinct,
                            "in-sort distinct differs from the oracle");
                });
                check_case("InStream distinct " + name, [&] {
                    const auto plan = witnessed_in_stream(plain_sort(shape, rows, key), options, key, Grouping::distinct());
                    require(execute(*plan, directory.path()).rows == expected_distinct,
                            "in-stream distinct differs from the oracle");
                });
                check_case("Sort grouping " + name, [&] {
                    const auto plan = witnessed_in_sort(relation(shape, rows, 0), options, key, Grouping::aggregate(aggregates));
                    require(execute(*plan, directory.path()).rows == expected_groups,
                            "in-sort grouping differs from the oracle");
                });
                check_case("InStream grouping " + name, [&] {
                    const auto plan = witnessed_in_stream(plain_sort(shape, rows, key), options, key,
                                                          Grouping::aggregate(aggregates));
                    require(execute(*plan, directory.path()).rows == expected_groups,
                            "in-stream grouping differs from the oracle");
                });
            }
        }
    }
}

constexpr std::uint64_t right_salt = 0x5bd1e995;

const char* mode_name(MergeJoinMode mode) {
    switch (mode) {
        case MergeJoinMode::Inner: return "inner";
        case MergeJoinMode::LeftOuter: return "left outer";
        case MergeJoinMode::RightOuter: return "right outer";
        case MergeJoinMode::FullOuter: return "full outer";
        case MergeJoinMode::LeftSemi: return "left semi";
        case MergeJoinMode::RightSemi: return "right semi";
        case MergeJoinMode::LeftAnti: return "left anti";
        case MergeJoinMode::RightAnti: return "right anti";
        case MergeJoinMode::Intersect: return "intersect";
        case MergeJoinMode::Union: return "union";
        case MergeJoinMode::Except: return "except";
    }
    return "unknown";
}

// Left and right sizes: empty sides, single rows, small inputs, inputs at the memory fit, and inputs beyond it.
std::vector<std::pair<std::uint64_t, std::uint64_t>> join_sizes(const Boundaries& boundaries) {
    return {{0, 0}, {0, 7}, {7, 0}, {1, 1}, {3, 29}, {29, 100}, {boundaries.fit, boundaries.fit},
            {boundaries.fit + 1, 2 * boundaries.fit + 1}};
}

const std::string padding = "NULL|NULL|NULL|NULL";

std::vector<std::string> join_oracle(const std::vector<Tuple>& left, const std::vector<Tuple>& right,
                                     const SortKey& key, MergeJoinMode mode) {
    std::vector<std::string> rows;
    std::vector<bool> right_matched(right.size(), false);
    for (const auto& l : left) {
        bool matched = false;
        for (std::size_t j = 0; j < right.size(); j++) {
            if (!sql_equal(l, right[j], key)) {
                continue;
            }
            matched = true;
            right_matched[j] = true;
            if (mode == MergeJoinMode::Inner || mode == MergeJoinMode::LeftOuter ||
                mode == MergeJoinMode::RightOuter || mode == MergeJoinMode::FullOuter) {
                rows.push_back(text(l) + '|' + text(right[j]));
            }
        }
        if ((mode == MergeJoinMode::LeftSemi && matched) || (mode == MergeJoinMode::LeftAnti && !matched)) {
            rows.push_back(text(l));
        }
        if (!matched && (mode == MergeJoinMode::LeftOuter || mode == MergeJoinMode::FullOuter)) {
            rows.push_back(text(l) + '|' + padding);
        }
    }
    for (std::size_t j = 0; j < right.size(); j++) {
        const bool matched = right_matched[j];
        if ((mode == MergeJoinMode::RightSemi && matched) || (mode == MergeJoinMode::RightAnti && !matched)) {
            rows.push_back(text(right[j]));
        }
        if (!matched && (mode == MergeJoinMode::RightOuter || mode == MergeJoinMode::FullOuter)) {
            rows.push_back(padding + '|' + text(right[j]));
        }
    }
    return sorted(rows);
}

// Every input between the fit and the single-merge boundary must merge in one step, so the boundaries mark real transitions rather than lucky sizes.
void test_merge_levels_change_once() {
    rqe::test::TemporaryDirectory directory;
    for (const auto shape : shapes) {
        for (const bool compound : {false, true}) {
            const auto boundaries = find_boundaries(shape, compound, directory.path());
            // Presorted keys have no single-merge boundary, so their sizes stop at twice the fit, where others reach theirs.
            const std::uint64_t last = presorted(shape, compound) ? 2 * boundaries.fit : boundaries.single_merge;
            check_case(std::string{"Sort merge levels "} + shape_name(shape) + (compound ? " compound" : " single"), [&] {
                for (std::uint64_t rows = 1; rows <= last; rows++) {
                    const auto outcome = execute(*plain_sort(shape, rows, make_key(compound)), directory.path());
                    const auto& metrics = outcome.sorts.back();
                    require((metrics.initial_run_count > 0) == (rows > boundaries.fit),
                            "a sort spilled on the wrong side of its fit");
                    require(metrics.intermediate_merge_count == 0, "a sort merged twice below its single-merge boundary");
                    require(!presorted(shape, compound) || metrics.final_fan_in <= 1,
                            "presorted runs were merged instead of read as one chain");
                }
            });
        }
    }
}

// In-sort distinct and grouping hold collapsed groups rather than input rows, so their own plans are searched with each key form.
// The search finds the largest input that writes no run and the largest merged in one step.
// Shapes with few keys collapse to a handful of groups and must never spill, however large the input.
void test_in_sort_grouping_boundaries() {
    rqe::test::TemporaryDirectory directory;
    const auto options = witnessed();
    for (const auto shape : shapes) {
        const bool few_keys = shape == Shape::Duplicates || shape == Shape::Constant || shape == Shape::Nulls;
        for (const bool compound : {false, true}) {
            const auto sort_boundaries = find_boundaries(shape, compound, directory.path());
            const SortKey key = make_key(compound);
            for (const bool distinct : {true, false}) {
                const Grouping grouping = distinct ? Grouping::distinct() : Grouping::aggregate(aggregates);
                const auto run = [&](std::uint64_t rows) {
                    return execute(*witnessed_in_sort(relation(shape, rows, 0), options, key, grouping), directory.path());
                };
                const std::string name = std::string{distinct ? "Sort distinct " : "Sort grouping "} + shape_name(shape) +
                                         (compound ? " compound" : " single");
                if (shape == Shape::Random) {
                    // Random keys come from a range that grows with the row count, so earlier keys change with every size and collapse is not monotonic.
                    // A binary search would print a boundary inside a flip-flopping region.
                    // So every size runs instead and the first transitions are reported as samples.
                    std::optional<std::uint64_t> first_spill;
                    std::optional<std::uint64_t> first_merge;
                    check_case(name + " sampled transitions", [&] {
                        for (std::uint64_t rows = 1; rows <= sort_boundaries.single_merge; rows++) {
                            const auto outcome = run(rows);
                            const auto& metrics = outcome.sorts.back();
                            require(metrics.intermediate_merge_count <= 1,
                                    "random-key grouping merged three times within the sort's single-merge range");
                            const bool spilled = metrics.initial_run_count > 0;
                            const bool merged = metrics.intermediate_merge_count > 0;
                            if ((spilled && !first_spill) || (merged && !first_merge)) {
                                require(outcome.rows == grouping_oracle(shape, rows, key, distinct) &&
                                        run(rows - 1).rows == grouping_oracle(shape, rows - 1, key, distinct),
                                        "random-key grouping at a sampled transition differs from the oracle");
                            }
                            first_spill = first_spill ? first_spill : spilled ? std::optional{rows} : std::nullopt;
                            first_merge = first_merge ? first_merge : merged ? std::optional{rows} : std::nullopt;
                        }
                        require(first_spill && first_merge, "random-key grouping never spilled or never merged twice");
                    });
                    std::cout << name << ": sampled, first spill at " << *first_spill << " rows, first second merge pass at "
                              << *first_merge << " rows (keys vary with size)\n";
                    continue;
                }
                const std::uint64_t cap = 16 * sort_boundaries.fit;
                const auto fit = largest_within(cap, [&](std::uint64_t rows) {
                    return run(rows).sorts.back().initial_run_count == 0;
                });
                if (presorted(shape, compound) && !few_keys) {
                    // Groups of presorted keys arrive in order, so their runs form one chain and never need a second merge pass.
                    std::cout << name << ": in memory up to " << fit.value_or(0) << " rows, one chained merge input beyond\n";
                    check_case(name + " presorted chain", [&] {
                        require(fit.has_value(), "a grouping over many presorted keys never spilled");
                        for (const auto rows : {*fit, *fit + 1, 4 * *fit}) {
                            const auto outcome = run(rows);
                            const auto& metrics = outcome.sorts.back();
                            require(outcome.rows == grouping_oracle(shape, rows, key, distinct),
                                    "presorted grouping differs from the oracle");
                            require((metrics.initial_run_count > 0) == (rows > *fit),
                                    "presorted grouping spilled on the wrong side of its fit");
                            require(metrics.intermediate_merge_count == 0 && metrics.final_fan_in <= 1,
                                    "presorted grouping runs were merged instead of read as one chain");
                        }
                    });
                    continue;
                }
                std::optional<std::uint64_t> single;
                if (!few_keys) {
                    single = largest_within(16 * sort_boundaries.single_merge, [&](std::uint64_t rows) {
                        return run(rows).sorts.back().intermediate_merge_count == 0;
                    });
                }
                std::cout << name << ": " << (fit ? "in memory up to " + std::to_string(*fit) + " rows"
                                                  : "never spilled up to " + std::to_string(cap) + " rows")
                          << (single ? ", one merge step up to " + std::to_string(*single) + " rows" : "") << '\n';
                check_case(name + " memory boundaries", [&] {
                    require(fit.has_value() != few_keys, few_keys ? "a grouping with few keys spilled" :
                                                                     "a grouping over many keys never spilled");
                    require(few_keys || single.has_value(), "a grouping over many keys never merged twice");
                    std::vector<std::uint64_t> sizes{cap};
                    if (fit) {
                        sizes = {*fit, *fit + 1, *single, *single + 1};
                        // These shapes keep their first rows as the input grows, so between the two boundaries every input spills and merges in one step.
                        for (std::uint64_t rows = *fit + 2; rows < *single; rows++) {
                            const auto between = run(rows);
                            const auto& metrics = between.sorts.back();
                            require(metrics.initial_run_count > 0 && metrics.intermediate_merge_count == 0,
                                    "in-sort grouping changed merge level between its boundaries");
                        }
                    }
                    for (const auto rows : sizes) {
                        const auto outcome = run(rows);
                        const auto& metrics = outcome.sorts.back();
                        require(outcome.rows == grouping_oracle(shape, rows, key, distinct),
                                "in-sort grouping at its memory boundary differs from the oracle");
                        require((metrics.initial_run_count > 0) == (fit && rows > *fit),
                                "in-sort grouping spilled on the wrong side of its boundary");
                        require(!single || (metrics.intermediate_merge_count > 0) == (rows > *single),
                                "in-sort grouping merged twice on the wrong side of its boundary");
                    }
                });
            }
        }
    }
}

// Requires rows ordered by the key columns at the front of each row's text, with no ties when strict.
void require_key_order(const std::vector<std::string>& rows, const SortKey& key, bool strict) {
    const auto leading = [](const std::string& row) {
        Tuple tuple;
        const auto first = row.find('|');
        if (const auto k1 = row.substr(0, first); k1 != "NULL") {
            tuple.k1 = std::stoll(k1);
        }
        if (first != std::string::npos) {
            if (const auto k2 = row.substr(first + 1, row.find('|', first + 1) - first - 1); k2 != "NULL") {
                tuple.k2 = k2;
            }
        }
        return tuple;
    };
    for (std::size_t i = 1; i < rows.size(); i++) {
        const int order = compare_keys(leading(rows[i - 1]), leading(rows[i]), key);
        require(order < 0 || (!strict && order == 0), "result rows are out of key order");
    }
}

// Right and full outer joins order rows by whichever side is present, so padded rows are judged by their right key.
// A padded row starts with the four NULL left columns, which no input row can match because seq is never NULL.
std::vector<std::string> populated_side_keys(const std::vector<std::string>& rows) {
    std::vector<std::string> keys;
    for (const auto& row : rows) {
        keys.push_back(row.starts_with(padding + '|') ? row.substr(padding.size() + 1) : row);
    }
    return keys;
}

// Explicit tuples as a relation, for inputs that must arrive already sorted.
std::unique_ptr<Plan> tuple_relation(const std::vector<Tuple>& tuples) {
    std::vector<Row> rows;
    for (const auto& tuple : tuples) {
        rows.push_back(Row{{tuple.k1 ? Value{*tuple.k1} : Value::null(DataType::Int64),
                            tuple.k2 ? Value{*tuple.k2} : Value::null(DataType::String), Value{tuple.seq},
                            Value{tuple.payload}}});
    }
    return std::make_unique<ScanPlan>(full_schema(), std::move(rows));
}

// A join buffers each right key group it pairs, and moves a group that outgrows memory to a run file.
// With sorted scans as inputs nothing else writes, so the largest group held in memory can be searched directly.
void test_join_group_spill_boundary() {
    rqe::test::TemporaryDirectory directory;
    const auto options = witnessed();
    const SortKey key = make_key(false);
    const auto tuples = [](std::initializer_list<std::int64_t> keys, std::uint64_t group, std::uint64_t salt) {
        std::vector<Tuple> result;
        for (const auto k : keys) {
            const std::uint64_t copies = k == 1 ? group : 1;
            for (std::uint64_t i = 0; i < copies; i++) {
                const auto seq = static_cast<std::int64_t>(salt + result.size());
                result.push_back({k, std::string(1, static_cast<char>('a' + seq % 3)), seq,
                                  std::string(16 + seq % 24, static_cast<char>('a' + seq % 26))});
            }
        }
        return result;
    };
    // Three left rows share key 1, so the right group is replayed for each of them.
    const auto left = [&] { return tuples({0, 1, 1, 1, 2}, 1, 0); };
    const auto right = [&](std::uint64_t group) { return tuples({0, 1, 3}, group, 1000); };
    const auto run = [&](std::uint64_t group, MergeJoinMode mode) {
        return execute(*witnessed_join(tuple_relation(left()), tuple_relation(right(group)), key, key, mode, options),
                       directory.path());
    };
    // Each mode keeps different witness state and output rows beside the group, so each has its own boundary.
    for (const auto mode : {MergeJoinMode::Inner, MergeJoinMode::LeftOuter, MergeJoinMode::RightOuter, MergeJoinMode::FullOuter}) {
        const auto fit = largest_within(4096, [&](std::uint64_t group) { return run(group, mode).bytes_written == 0; });
        std::cout << "MergeJoin " << mode_name(mode) << " key group: in memory up to "
                  << (fit ? std::to_string(*fit) : "4096+") << " rows\n";
        check_case(std::string{"MergeJoin key group boundary "} + mode_name(mode), [&] {
            require(fit.has_value(), "a key group never spilled");
            for (const auto group : {*fit, *fit + 1}) {
                const auto outcome = run(group, mode);
                require((outcome.bytes_written > 0) == (group > *fit), "a key group spilled on the wrong side of its boundary");
                require_key_order(populated_side_keys(outcome.rows), key, false);
                require(sorted(outcome.rows) == join_oracle(left(), right(group), key, mode),
                        "join at its key group boundary differs from the nested-loop oracle");
            }
        });
    }
}

void test_merge_join_modes() {
    rqe::test::TemporaryDirectory directory;
    const auto options = witnessed();
    const std::array modes{MergeJoinMode::Inner, MergeJoinMode::LeftOuter, MergeJoinMode::RightOuter,
                           MergeJoinMode::FullOuter, MergeJoinMode::LeftSemi, MergeJoinMode::RightSemi,
                           MergeJoinMode::LeftAnti, MergeJoinMode::RightAnti};
    for (const auto shape : shapes) {
        for (const bool compound : {false, true}) {
            const auto boundaries = find_boundaries(shape, compound, directory.path());
            for (const auto& [left_rows, right_rows] : join_sizes(boundaries)) {
                const SortKey key = make_key(compound);
                const auto left = make_tuples(shape, left_rows, 0);
                const auto right = make_tuples(shape, right_rows, right_salt);
                for (const auto mode : modes) {
                    const std::string name = std::string{"MergeJoin "} + mode_name(mode) + ' ' + shape_name(shape) + (compound ? " compound " : " single ") +
                                             std::to_string(left_rows) + 'x' + std::to_string(right_rows);
                    check_case(name, [&] {
                        const auto plan = witnessed_join(witnessed_sort(relation(shape, left_rows, 0), options, key),
                                                         witnessed_sort(relation(shape, right_rows, right_salt),
                                                                        options, key),
                                                         key, key, mode, options);
                        const auto rows = execute(*plan, directory.path()).rows;
                        const bool either_side = mode == MergeJoinMode::RightOuter || mode == MergeJoinMode::FullOuter;
                        require_key_order(either_side ? populated_side_keys(rows) : rows, key, false);
                        require(sorted(rows) == join_oracle(left, right, key, mode),
                                "join result differs from the nested-loop oracle");
                    });
                }
            }
        }
    }
}

void test_set_operations() {
    rqe::test::TemporaryDirectory directory;
    const auto options = witnessed();
    for (const auto shape : shapes) {
        for (const bool compound : {false, true}) {
            const auto boundaries = find_boundaries(shape, compound, directory.path());
            for (const auto& [left_rows, right_rows] : join_sizes(boundaries)) {
                const SortKey key = make_key(compound);
                std::set<std::string> left;
                std::set<std::string> right;
                for (const auto& tuple : make_tuples(shape, left_rows, 0)) {
                    left.insert(key_text(tuple, compound));
                }
                for (const auto& tuple : make_tuples(shape, right_rows, right_salt)) {
                    right.insert(key_text(tuple, compound));
                }
                for (const auto mode : {MergeJoinMode::Intersect, MergeJoinMode::Union, MergeJoinMode::Except}) {
                    // DISTINCT semantics with NULLs equal, so the oracle works on sets of row texts.
                    std::vector<std::string> expected;
                    if (mode == MergeJoinMode::Intersect) {
                        std::set_intersection(left.begin(), left.end(), right.begin(), right.end(),
                                              std::back_inserter(expected));
                    } else if (mode == MergeJoinMode::Union) {
                        std::set_union(left.begin(), left.end(), right.begin(), right.end(),
                                       std::back_inserter(expected));
                    } else {
                        std::set_difference(left.begin(), left.end(), right.begin(), right.end(),
                                            std::back_inserter(expected));
                    }
                    const std::string name = std::string{"MergeJoin "} + mode_name(mode) + ' ' + shape_name(shape) + (compound ? " compound " : " single ") +
                                             std::to_string(left_rows) + 'x' + std::to_string(right_rows);
                    check_case(name, [&] {
                        const auto plan = witnessed_join(
                            witnessed_sort(key_relation(shape, left_rows, 0, compound), options, key),
                            witnessed_sort(key_relation(shape, right_rows, right_salt, compound), options, key),
                            key, key, mode, options);
                        const auto rows = execute(*plan, directory.path()).rows;
                        require_key_order(rows, key, true);
                        require(sorted(rows) == expected, "set operation result differs from the set oracle");
                    });
                }
            }
        }
    }
}

}

int main() {
    const int result = rqe::test::run_tests({
        {"sort, distinct and grouping over the boundary matrix", test_sort_distinct_and_grouping},
        {"in-sort grouping memory boundaries", test_in_sort_grouping_boundaries},
        {"merge levels change once", test_merge_levels_change_once},
        {"every merge join mode over the boundary matrix", test_merge_join_modes},
        {"join key group spill boundary", test_join_group_spill_boundary},
        {"set operations over the boundary matrix", test_set_operations},
    });
    std::cout << cases << " witnessed cases checked against oracles\n";
    return result;
}
