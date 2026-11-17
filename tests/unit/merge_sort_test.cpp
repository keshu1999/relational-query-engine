#include "rqe/sort/merge_sort.hpp"

#include "common/test_helpers.hpp"
#include "rqe/data/row.hpp"
#include "rqe/sort/sort_key.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <limits>
#include <new>
#include <random>
#include <stdexcept>
#include <string>
#include <variant>
#include <vector>

namespace {

using namespace rqe;
using rqe::test::check_rows;
using rqe::test::require;
using rqe::test::require_throws;

Schema integer_schema() {
    return Schema{std::vector<Column>{{"key", DataType::Int64}, {"id", DataType::Int64}}};
}

// IDs are payload, not sort keys: they expose lost rows and unstable ties.
std::vector<Row> integer_rows(std::initializer_list<int> keys) {
    std::vector<Row> rows;
    std::int64_t id = 0;
    for (int key : keys) {
        rows.push_back(Row{{
            Value{key},
            Value{id}
        }});
        id++;
    }
    return rows;
}

void check_ids(const std::vector<Row>& rows, std::initializer_list<std::int64_t> expected) {
    require(rows.size() == expected.size(), "incorrect number of output rows");
    std::size_t index = 0;
    for (auto id : expected) {
        require(std::get<std::int64_t>(rows[index++].value(1).storage()) == id,
                "incorrect output ID order");
    }
}

// The common exact-storage helper intentionally does not equate NaNs.
// Local oracle also checks signed zeros and NaN signs survive row moves.
void check_output(const std::vector<Row>& actual, const std::vector<Row>& expected) {
    require(actual.size() == expected.size(), "sort changed row count");

    for (std::size_t i = 0; i < actual.size(); i++) {
        require(actual[i].column_count() == expected[i].column_count(), "sort changed row width");

        for (std::size_t j = 0; j < actual[i].column_count(); j++) {
            const auto& lhs = actual[i].value(j);
            const auto& rhs = expected[i].value(j);
            require(lhs.type() == rhs.type(), "sort changed declared value type");
            require(lhs.is_null() == rhs.is_null(), "sort changed NULL state");

            if (lhs.type() == DataType::Double && !lhs.is_null()) {
                const double a = std::get<double>(lhs.storage());
                const double b = std::get<double>(rhs.storage());
                require((std::isnan(a) && std::isnan(b)) || a == b, "incorrect double value");
                require(std::signbit(a) == std::signbit(b), "sort changed double sign");
            } else {
                require(lhs.storage() == rhs.storage(), "sort changed row contents or order");
            }
        }
    }
}

void check_against_standard(const Schema& schema, const SortKey& key, std::vector<Row> rows) {
    auto expected = rows;
    ExecutionStats reference_stats{};
    ExecutionStats actual_stats{};
    const RowComparator reference{schema, key, reference_stats};
    const RowComparator comparator{schema, key, actual_stats};
    std::stable_sort(expected.begin(), expected.end(), reference);
    stable_merge_sort(rows, comparator);
    check_output(rows, expected);

    stable_merge_sort(rows, comparator);
    check_output(rows, expected);
}

void check_invalid_input_unchanged(
    const Schema& schema, const SortKey& key, std::vector<Row> rows) {
    const auto original = rows;
    ExecutionStats stats{11, 13, 17, 19, 23, {}};
    const RowComparator comparator{schema, key, stats};
    require_throws<std::invalid_argument>([&] {
        stable_merge_sort(rows, comparator);
    }, "malformed input must be rejected before sorting");
    check_output(rows, original);
    require(stats.rows_scanned == 11 && stats.row_comparisons == 13 &&
            stats.key_column_comparisons == 17 && stats.bytes_read == 19 &&
            stats.bytes_written == 23, "validation failure changed statistics");
}

void test_empty() {
    ExecutionStats stats{};
    const RowComparator comparator{integer_schema(), SortKey{KeyColumn{0}}, stats};
    std::vector<Row> rows;
    stable_merge_sort(rows, comparator);
    require(rows.empty(), "empty input must stay empty");
    require(stats.row_comparisons == 0 && stats.key_column_comparisons == 0,
            "empty input must not require comparisons");
}

void test_singleton() {
    ExecutionStats stats{};
    const RowComparator comparator{integer_schema(), SortKey{KeyColumn{0}}, stats};
    auto rows = integer_rows({42});
    const auto expected = rows;
    stable_merge_sort(rows, comparator);
    check_rows(rows, expected);
    require(stats.row_comparisons == 0 && stats.key_column_comparisons == 0,
            "singleton must not require comparisons");
}

void test_two_rows() {
    std::vector<std::vector<rqe::Row>> multiple_rows = {
        integer_rows({1, 2}),
        integer_rows({2, 1}),
        integer_rows({1, 1})
    };
    for (auto rows : multiple_rows) {
        check_against_standard(integer_schema(), SortKey{KeyColumn{0}}, rows);
    }
}

void test_sorted_and_reverse() {
    const std::vector<SortDirection> directions = {SortDirection::Ascending, SortDirection::Descending};
    std::vector<std::vector<rqe::Row>> multiple_rows = {
        integer_rows({-3, -2, -1, 0, 1, 2, 3}),
        integer_rows({3, 2, 1, 0, -1, -2, -3})
    };
    for (auto direction : directions) {
        for (auto rows : multiple_rows) {
            check_against_standard(integer_schema(), SortKey{KeyColumn{0, direction}}, rows);
        }
    }
}

void test_stability_across_halves() {
    ExecutionStats stats{};
    const RowComparator comparator{integer_schema(), SortKey{KeyColumn{0}}, stats};
    auto rows = integer_rows({2, 1, 2, 1, 2, 1, 2});
    stable_merge_sort(rows, comparator);
    check_ids(rows, {1, 3, 5, 0, 2, 4, 6});
    check_rows(rows, {Row{{Value{1}, Value{1}}}, Row{{Value{1}, Value{3}}},
                      Row{{Value{1}, Value{5}}}, Row{{Value{2}, Value{0}}},
                      Row{{Value{2}, Value{2}}}, Row{{Value{2}, Value{4}}},
                      Row{{Value{2}, Value{6}}}});
}

void test_all_equal() {
    check_against_standard(integer_schema(), SortKey{KeyColumn{0}}, integer_rows({7, 7, 7, 7, 7}));
}

void test_empty_key() {
    ExecutionStats stats{};
    const RowComparator comparator{integer_schema(), SortKey{}, stats};
    auto rows = integer_rows({4, -1, 3, 0, 9});
    const auto expected = rows;
    stable_merge_sort(rows, comparator);
    check_rows(rows, expected);
    require(stats.key_column_comparisons == 0, "empty sort key must not compare columns");
}

void test_zero_column_rows() {
    check_against_standard(Schema{std::vector<Column>{}}, SortKey{}, std::vector<Row>(9));
}

void test_integer_extremes() {
    const auto low = std::numeric_limits<std::int64_t>::min();
    const auto high = std::numeric_limits<std::int64_t>::max();

    std::vector<Row> rows{
        Row{{Value{high}, Value{0}}},
        Row{{Value{0}, Value{1}}},
        Row{{Value{low}, Value{2}}},
        Row{{Value{high}, Value{3}}},
        Row{{Value{-1}, Value{4}}},
        Row{{Value{low}, Value{5}}},
    };

    check_against_standard(integer_schema(), SortKey{KeyColumn{0}}, rows);
}

void test_compound_keys() {
    const Schema schema{std::vector<Column>{
        {"group", DataType::Int64},
        {"id", DataType::Int64},
        {"name", DataType::String}}
    };
    const SortKey key{
        KeyColumn{0},
        KeyColumn{2, SortDirection::Descending}
    };
    std::vector<Row> rows{
        Row{{Value{2}, Value{0}, Value{"a"}}},
        Row{{Value{1}, Value{1}, Value{"a"}}},
        Row{{Value{1}, Value{2}, Value{"z"}}},
        Row{{Value{2}, Value{3}, Value{"z"}}},
        Row{{Value{1}, Value{4}, Value{"z"}}},
        Row{{Value{1}, Value{5}, Value{"b"}}},
    };
    check_against_standard(schema, key, rows);
    ExecutionStats stats{};
    const RowComparator comparator{schema, key, stats};
    stable_merge_sort(rows, comparator);
    check_ids(rows, {2, 4, 5, 1, 3, 0});
}

void test_strings_and_booleans() {
    const Schema schema{std::vector<Column>{
        {"flag", DataType::Boolean},
        {"id", DataType::Int64},
        {"text", DataType::String}
    }};
    const std::string long_prefix(2048, 'x');
    const std::vector<Row> rows{
        Row{{Value{true}, Value{0}, Value{long_prefix + "b"}}},
        Row{{Value{false}, Value{1}, Value{std::string{"a\0b", 3}}}},
        Row{{Value{true}, Value{2}, Value{long_prefix + "a"}}},
        Row{{Value{false}, Value{3}, Value{""}}},
        Row{{Value{false}, Value{4}, Value{"a"}}},
        Row{{Value{true}, Value{5}, Value{long_prefix + "a"}}},
    };
    const std::vector<SortDirection> directions = {SortDirection::Ascending, SortDirection::Descending};
    for (auto direction : directions) {
        check_against_standard(schema, SortKey{
            KeyColumn{0, direction},
            KeyColumn{2}
        }, rows);
        check_against_standard(schema, SortKey{
            KeyColumn{2, direction},
            KeyColumn{0}
        },rows);
    }
}

void test_nulls_and_special_doubles() {
    const Schema schema{std::vector<Column>{
        {"key", DataType::Double, true},
        {"id", DataType::Int64}
    }};
    const double nan = std::numeric_limits<double>::quiet_NaN();
    const double inf = std::numeric_limits<double>::infinity();
    const std::vector<Row> input{
        Row{{Value{nan}, Value{0}}},
        Row{{Value::null(DataType::Double), Value{1}}},
        Row{{Value{0.0}, Value{2}}},
        Row{{Value{-inf}, Value{3}}},
        Row{{Value{-0.0}, Value{4}}},
        Row{{Value{-nan}, Value{5}}},
        Row{{Value{inf}, Value{6}}},
        Row{{Value::null(DataType::Double), Value{7}}},
        Row{{Value{-1.5}, Value{8}}},
    };
    const std::vector<SortDirection> directions = {SortDirection::Ascending, SortDirection::Descending};
    const std::vector<NullOrder> null_orders = {NullOrder::First, NullOrder::Last};

    for (auto direction : directions) {
        for (auto null_order : null_orders) {
            const SortKey key{KeyColumn{0, direction, null_order}};
            check_against_standard(schema, key, input);
            auto rows = input;
            ExecutionStats stats{};
            const RowComparator comparator{schema, key, stats};
            stable_merge_sort(rows, comparator);
            if (direction == SortDirection::Ascending) {
                if (null_order == NullOrder::First) {
                    check_ids(rows, {1, 7, 3, 8, 2, 4, 6, 0, 5});
                } else {
                    check_ids(rows, {3, 8, 2, 4, 6, 0, 5, 1, 7});
                }
            } else {
                if (null_order == NullOrder::First) {
                    check_ids(rows, {1, 7, 0, 5, 6, 2, 4, 8, 3});
                } else {
                    check_ids(rows, {0, 5, 6, 2, 4, 8, 3, 1, 7});
                }
            }
        }
    }
}

void test_comparison_statistics() {
    ExecutionStats stats{11, 13, 17, 19, 23, {}};
    const auto initial = stats;
    const RowComparator comparator{integer_schema(), SortKey{KeyColumn{0}}, stats};
    auto rows = integer_rows({4, 1, 3, 2});
    stable_merge_sort(rows, comparator);
    check_ids(rows, {1, 3, 2, 0});

    require(stats.row_comparisons > initial.row_comparisons &&
            stats.key_column_comparisons > initial.key_column_comparisons,
            "sorting must accumulate comparisons without resetting existing counts");

    // Compare increments rather than requiring one particular merge strategy.
    require(stats.row_comparisons - initial.row_comparisons ==
            stats.key_column_comparisons - initial.key_column_comparisons,
            "each single-key row comparison must count exactly one key comparison");

    require(stats.rows_scanned == 11 && stats.bytes_read == 19 && stats.bytes_written == 23,
            "in-memory sorting changed unrelated statistics");
}

void test_seeded_sizes_and_comparison_bound() {
    std::mt19937_64 generator{42};
    const std::vector<std::size_t> counts{
        0, 1, 2, 3, 5, 7, 8, 9, 10, 15, 16, 17, 29, 31, 32, 33,
        100, 257, 576, 1000, 4096
    };
    for (std::size_t count : counts) {
        std::vector<Row> input;
        for (std::size_t i = 0; i < count; i++) {
            const auto key = static_cast<std::int64_t>(generator() % 41) - 20;
            input.push_back(Row{{
                Value{key},
                Value{static_cast<std::int64_t>(i)}
            }});
        }
        const std::vector<SortDirection> directions = {SortDirection::Ascending, SortDirection::Descending};
        for (auto direction : directions) {
            const SortKey key{KeyColumn{0, direction}};
            check_against_standard(integer_schema(), key, input);
            auto rows = input;
            ExecutionStats stats{};
            const RowComparator comparator{integer_schema(), key, stats};
            stable_merge_sort(rows, comparator);
            std::size_t levels = 0;
            for (std::size_t width = 1; width < count; width *= 2) {
                levels++;
            }
            require(stats.row_comparisons <= count * levels,
                    "comparison count exceeds n * ceil(log2(n))");
            require(stats.row_comparisons == stats.key_column_comparisons,
                    "single-key comparisons must examine exactly one column");
        }
    }
}

// Rows built from keys, with each row's position as its ID.
std::vector<Row> rows_with_keys(const std::vector<std::int64_t>& keys) {
    std::vector<Row> rows;
    for (std::size_t i = 0; i < keys.size(); i++) {
        rows.push_back(Row{{Value{keys[i]}, Value{static_cast<std::int64_t>(i)}}});
    }
    return rows;
}

// Input that never falls or never rises is one ordered stretch, ties included, so sorting it takes one comparison per row after the first.
// Falling input with ties keeps them in input order, also when the stretch starts with them.
void test_presorted_input_takes_linear_comparisons() {
    const std::vector<std::function<std::int64_t(std::int64_t)>> shapes = {
        [](std::int64_t i) { return i; },
        [](std::int64_t i) { return -i; },
        [](std::int64_t i) { return i / 3; },
        [](std::int64_t i) { return (1000 - i) / 2; },
        [](std::int64_t i) { return (1000 - i) / 7; },
        [](std::int64_t i) { return i < 5 ? 1000 : -i / 4; },
        [](std::int64_t) { return 7; }};
    for (const auto& shape : shapes) {
        std::vector<std::int64_t> keys;
        for (std::int64_t i = 0; i < 1000; i++) {
            keys.push_back(shape(i));
        }
        auto rows = rows_with_keys(keys);
        check_against_standard(integer_schema(), SortKey{KeyColumn{0}}, rows);
        ExecutionStats stats{};
        const RowComparator comparator{integer_schema(), SortKey{KeyColumn{0}}, stats};
        stable_merge_sort(rows, comparator);
        require(stats.row_comparisons == keys.size() - 1, "presorted input took more than one comparison per row");
    }
}

// A few ordered stretches keep equal keys in input order, whether they rise with ties, fall strictly, or arrive in reverse block order.
// The fourth input's second stretch ends on the first one's smallest key, and the fifth repeats one key inside a falling stretch.
void test_ordered_stretches_stay_stable() {
    std::vector<std::vector<std::int64_t>> inputs(5);
    for (std::int64_t block = 0; block < 4; block++) {
        for (std::int64_t i = 0; i < 160; i++) {
            inputs[0].push_back(i / 8);
            inputs[1].push_back(159 - i);
            inputs[2].push_back((3 - block) * 160 + i);
        }
    }
    for (std::int64_t i = 0; i < 640; i++) {
        inputs[3].push_back(i < 320 ? 160 + i : i < 481 ? i - 320 : i - 481);
        inputs[4].push_back(639 - i + (i > 320));
    }
    for (const auto& keys : inputs) {
        check_against_standard(integer_schema(), SortKey{KeyColumn{0}}, rows_with_keys(keys));
    }
}

// Rows over a three-column key mixing types, directions and NULL orders, drawn from small domains so neighbors often share prefixes.
Schema coded_schema() {
    return Schema{std::vector<Column>{{"a", DataType::Int64, true}, {"b", DataType::String, true},
                                      {"c", DataType::Double}, {"id", DataType::Int64}}};
}

SortKey coded_key() {
    return SortKey{KeyColumn{0}, KeyColumn{1, SortDirection::Descending, NullOrder::First}, KeyColumn{2}};
}

std::vector<Row> coded_rows(std::mt19937_64& generator, std::size_t count, int shape) {
    const char* texts[] = {"", "a", "ab", "b"};
    std::vector<Row> rows;
    for (std::size_t i = 0; i < count; i++) {
        const auto pick = [&](std::uint64_t n) { return static_cast<std::int64_t>(generator() % n); };
        std::int64_t a = pick(4);
        if (shape == 1) {
            a = static_cast<std::int64_t>(i / 7);
        } else if (shape == 2) {
            a = static_cast<std::int64_t>(count - i) / 3;
        } else if (shape == 3) {
            a = 1;
        }
        const std::int64_t b = pick(5);
        rows.push_back(Row{{a == 3 && shape == 0 ? Value::null(DataType::Int64) : Value{a},
                            b == 4 ? Value::null(DataType::String) : Value{texts[b]},
                            Value{static_cast<double>(pick(3)) - 0.5}, Value{static_cast<std::int64_t>(i)}}});
    }
    return rows;
}

// The offsets a sort returns are each row's first key difference from its predecessor, and coding changes the column reads alone.
void test_sort_offsets_match_neighbors() {
    std::mt19937_64 generator{7};
    std::uint64_t coded_columns = 0;
    std::uint64_t plain_columns = 0;
    std::uint64_t decided = 0;
    for (std::size_t count : {0, 1, 2, 3, 5, 17, 64, 100, 257, 1000, 3000}) {
        for (int shape = 0; shape < 4; shape++) {
            auto rows = coded_rows(generator, count, shape);
            auto plain_rows = rows;
            ExecutionStats coded{};
            ExecutionStats plain{};
            ExecutionStats oracle{};
            const RowComparator coded_comparator{coded_schema(), coded_key(), coded};
            const RowComparator plain_comparator{coded_schema(), coded_key(), plain};
            const RowComparator oracle_comparator{coded_schema(), coded_key(), oracle};
            std::vector<std::uint8_t> offsets;
            stable_merge_sort(rows, coded_comparator, offsets);
            stable_merge_sort(plain_rows, plain_comparator);
            check_output(rows, plain_rows);
            require(offsets.size() == count, "the sort returned the wrong number of offsets");
            for (std::size_t i = 0; i < count; i++) {
                std::size_t expected = 0;
                if (i > 0) {
                    (void)oracle_comparator.compare_from(rows[i - 1], rows[i], 0, expected);
                }
                require(offsets[i] == expected, "a sorted row's offset is not its first key difference from its predecessor");
            }
            require(coded.row_comparisons == plain.row_comparisons, "coding changed the number of row comparisons");
            require(coded.key_column_comparisons <= plain.key_column_comparisons, "coding read more key columns");
            coded_columns += coded.key_column_comparisons;
            plain_columns += plain.key_column_comparisons;
            decided += coded.offset_decided_comparisons;
        }
    }
    require(coded_columns < plain_columns && decided > 0, "offset-value coding saved no key column reads");
}

// Cache-sized stretches merged at once give exactly the whole sort's order, ties included, with each offset the row's first key difference.
// Stretch sizes run from single rows to more than the input, over random, rising, falling and constant keys, with and without offsets.
void test_cache_runs_match_whole_sort() {
    std::mt19937_64 generator{11};
    for (std::size_t count : {0, 1, 2, 3, 63, 64, 65, 129, 1000, 3001}) {
        for (std::size_t run_rows : {1, 2, 3, 7, 64, 500, 5000}) {
            for (int shape = 0; shape < 4; shape++) {
                const auto input = coded_rows(generator, count, shape);
                auto whole = input;
                ExecutionStats whole_stats{};
                stable_merge_sort(whole, RowComparator{coded_schema(), coded_key(), whole_stats});
                const std::size_t expected = run_rows > 1 && count > run_rows ? (count + run_rows - 1) / run_rows : 0;
                std::uint64_t uncoded_comparisons = 0;
                for (bool coded : {false, true}) {
                    auto rows = input;
                    ExecutionStats stats{};
                    const RowComparator comparator{coded_schema(), coded_key(), stats};
                    std::vector<std::uint8_t> offsets;
                    const std::size_t stretches = coded ? stable_merge_sort(rows, comparator, offsets, run_rows)
                                                        : stable_merge_sort(rows, comparator, run_rows);
                    check_output(rows, whole);
                    require(stretches == 0 || stretches == expected, "the sort reported the wrong number of cache runs");
                    require(shape != 0 || count < 129 || stretches == expected, "unordered keys skipped the cache runs");
                    // A many-way merge pays for every tree level, while binary merges stop early on partly ordered keys.
                    const std::uint64_t allowance = whole_stats.row_comparisons * (shape == 0 ? 8 : 30) / 100;
                    require(stats.row_comparisons <= whole_stats.row_comparisons + allowance + stretches,
                            "cache runs took far more comparisons than the whole sort");
                    if (!coded) {
                        uncoded_comparisons = stats.row_comparisons;
                        continue;
                    }
                    require(stats.row_comparisons == uncoded_comparisons, "offsets changed the cache-run comparisons");
                    require(offsets.size() == count, "the sort returned the wrong number of offsets");
                    ExecutionStats oracle{};
                    const RowComparator oracle_comparator{coded_schema(), coded_key(), oracle};
                    for (std::size_t i = 1; i < count; i++) {
                        std::size_t difference = 0;
                        (void)oracle_comparator.compare_from(rows[i - 1], rows[i], 0, difference);
                        require(offsets[i] == difference, "a cache-run row's offset is not its first key difference");
                    }
                    require(count == 0 || offsets[0] == 0, "the first sorted row's offset is not 0");
                }
            }
        }
    }
}

// Input already in key order keeps its one comparison per row, since the scan for ordered stretches comes before cache runs.
void test_cache_runs_leave_presorted_input_linear() {
    std::vector<std::int64_t> keys(1000);
    for (std::size_t i = 0; i < keys.size(); i++) {
        keys[i] = static_cast<std::int64_t>(i / 3);
    }
    auto rows = rows_with_keys(keys);
    ExecutionStats stats{};
    const RowComparator comparator{integer_schema(), SortKey{KeyColumn{0}}, stats};
    require(stable_merge_sort(rows, comparator, 64) == 0 && stats.row_comparisons == 999,
            "presorted input left its linear path for cache runs");
}

void test_late_compound_key_failure_preserves_rows() {
    check_invalid_input_unchanged(integer_schema(),
        SortKey{KeyColumn{0}, KeyColumn{1}}, {
            Row{{Value{0}, Value{0}}},
            Row{{Value{1}, Value{"bad"}}},
            Row{{Value{0}, Value{0}}},
            Row{{Value{1}, Value{0}}},
        }
    );
}

void test_wrong_width_preserves_rows() {
    std::vector<Row> malformed_rows = {
        Row{},
        Row{{Value{1}}},
        Row{{Value{1}, Value{2}, Value{3}}}
    };
    for (const auto& malformed : malformed_rows) {
        for (std::size_t position = 0; position < 4; position++) {
            auto rows = integer_rows({4, 3, 2, 1});
            rows[position] = malformed;
            check_invalid_input_unchanged(integer_schema(), SortKey{KeyColumn{0}}, rows);
        }
    }
}

void test_invalid_non_key_column_preserves_rows() {
    check_invalid_input_unchanged(integer_schema(), SortKey{KeyColumn{0}}, {
        Row{{Value{3}, Value{0}}},
        Row{{Value{1}, Value{"bad payload"}}},
        Row{{Value{2}, Value{2}}},
    });
}

void test_invalid_nulls_preserve_rows() {
    check_invalid_input_unchanged(integer_schema(), SortKey{KeyColumn{0}}, {
        Row{{Value{3}, Value{0}}},
        Row{{Value{1}, Value::null(DataType::Int64)}},
    });
    const Schema nullable_schema{std::vector<Column>{
        {"key", DataType::Int64, true},
        {"id", DataType::Int64}
    }};
    check_invalid_input_unchanged(nullable_schema, SortKey{KeyColumn{0}}, {
        Row{{Value{3}, Value{0}}},
        Row{{Value::null(DataType::String), Value{1}}},
    });
}

void test_invalid_singleton_rejected() {
    std::vector<Row> malformed_rows = {
        Row{},
        Row{{Value{"bad"}, Value{1}}},
        Row{{Value{1}, Value::null(DataType::Int64)}}
    };
    for (const auto& malformed : malformed_rows) {
        check_invalid_input_unchanged(integer_schema(), SortKey{KeyColumn{0}}, {malformed});
    }
}

void test_empty_key_still_validates_rows() {
    check_invalid_input_unchanged(integer_schema(), SortKey{}, {
        Row{{Value{3}, Value{0}}},
        Row{{Value{1}, Value{"bad"}}},
    });
}

std::size_t budgeted_vector_charge(std::size_t count) {
    MemoryBudget budget{65536};
    std::size_t charge;
    {
        BudgetedRows rows{BudgetAllocator<Row>{budget}};
        rows.reserve(count);
        charge = budget.used_bytes();
    }
    require(budget.used_bytes() == 0, "calibration leaked its allocation");
    return charge;
}

// The merge's bookkeeping takes memory only when it fits, so a budget that holds the whole sort holds this one too.
void test_cache_runs_fall_back_when_bookkeeping_does_not_fit() {
    std::mt19937_64 generator{5};
    std::vector<std::int64_t> keys(200);
    for (auto& key : keys) {
        key = static_cast<std::int64_t>(generator() % 50);
    }
    const auto expected = rows_with_keys(keys);
    std::vector<Row> whole = expected;
    ExecutionStats whole_stats{};
    stable_merge_sort(whole, RowComparator{integer_schema(), SortKey{KeyColumn{0}}, whole_stats});
    const auto charge = budgeted_vector_charge(keys.size());
    for (const std::size_t extra : {std::size_t{0}, std::size_t{4096}}) {
        MemoryBudget budget{2 * charge + extra};
        {
            BudgetedRows rows{BudgetAllocator<Row>{budget}};
            rows.reserve(keys.size());
            for (const auto& row : expected) {
                rows.push_back(row);
            }
            ExecutionStats stats{};
            const RowComparator comparator{integer_schema(), SortKey{KeyColumn{0}}, stats};
            const std::size_t stretches = stable_merge_sort(rows, rows.size(), comparator, 16);
            require(stretches == (extra == 0 ? 0 : 13), "cache runs ignored whether their bookkeeping fits");
            require(budget.peak_bytes() <= 2 * charge + extra && budget.used_bytes() == charge,
                    "cache runs broke the budget or leaked their bookkeeping");
            for (std::size_t i = 0; i < rows.size(); i++) {
                rqe::test::check_row(rows[i], whole[i]);
            }
        }
        require(budget.used_bytes() == 0, "the budgeted sort leaked storage");
    }
}

void test_budgeted_sort_exact_fit_and_stability() {
    const auto charge = budgeted_vector_charge(4);
    MemoryBudget budget{2 * charge};
    {
        BudgetedRows rows{BudgetAllocator<Row>{budget}};
        rows.reserve(4);
        for (auto& row : integer_rows({2, 1, 2, 1})) {
            rows.push_back(std::move(row));
        }
        ExecutionStats stats{};
        const RowComparator comparator{integer_schema(), SortKey{KeyColumn{0}}, stats};
        stable_merge_sort(rows, comparator);
        require(budget.used_bytes() == charge && budget.peak_bytes() == 2 * charge,
                "scratch accounting or release is incorrect");
        const std::int64_t expected[]{1, 3, 0, 2};
        for (std::size_t i = 0; i < rows.size(); i++) {
            require(std::get<std::int64_t>(rows[i].value(1).storage()) == expected[i],
                    "budgeted sort lost rows or stable ordering");
        }
        require(stats.row_comparisons > 0, "budgeted sort did not count comparisons");
    }
    require(budget.used_bytes() == 0, "budgeted sort leaked storage");
}

void test_budgeted_sort_scratch_failure_preserves_input() {
    const auto charge = budgeted_vector_charge(4);
    MemoryBudget budget{2 * charge - 1};
    {
        BudgetedRows rows{BudgetAllocator<Row>{budget}};
        rows.reserve(4);
        const auto expected = integer_rows({2, 1, 2, 1});
        for (const auto& row : expected) {
            rows.push_back(row);
        }
        ExecutionStats stats{};
        const RowComparator comparator{integer_schema(), SortKey{KeyColumn{0}}, stats};
        require_throws<std::bad_alloc>([&] { stable_merge_sort(rows, comparator); },
                                      "scratch allocation bypassed the budget");
        require(budget.used_bytes() == charge && budget.peak_bytes() == charge,
                "failed scratch allocation changed accounting");
        require(stats.row_comparisons == 0, "failed allocation compared rows");
        for (std::size_t i = 0; i < rows.size(); i++) {
            rqe::test::check_row(rows[i], expected[i]);
        }
    }
    require(budget.used_bytes() == 0, "failed sort leaked storage");
}

void test_budgeted_sort_validates_before_scratch_allocation() {
    MemoryBudget budget{65536};
    BudgetedRows rows{BudgetAllocator<Row>{budget}};
    rows.push_back(Row{{Value{1}, Value{0}}});
    rows.push_back(Row{{Value{2}, Value{"bad"}}});
    const auto charge = budget.used_bytes();
    const auto peak = budget.peak_bytes();
    ExecutionStats stats{};
    const RowComparator comparator{integer_schema(), SortKey{KeyColumn{0}}, stats};
    require_throws<std::invalid_argument>([&] { stable_merge_sort(rows, comparator); },
                                          "malformed budgeted row was accepted");
    require(budget.used_bytes() == charge && budget.peak_bytes() == peak,
            "invalid input caused a scratch allocation");
    require(std::get<std::int64_t>(rows[0].value(0).storage()) == 1
                && std::get<std::int64_t>(rows[1].value(0).storage()) == 2,
            "validation changed input order");
}

}

int main() {
    return rqe::test::run_tests({
        {"empty input", test_empty},
        {"singleton input", test_singleton},
        {"two rows", test_two_rows},
        {"sorted and reverse inputs", test_sorted_and_reverse},
        {"stability across merge halves", test_stability_across_halves},
        {"all keys equal", test_all_equal},
        {"empty sort key", test_empty_key},
        {"zero-column rows", test_zero_column_rows},
        {"integer extremes", test_integer_extremes},
        {"compound keys", test_compound_keys},
        {"strings and booleans", test_strings_and_booleans},
        {"NULLs, NaNs, infinities and signed zeros", test_nulls_and_special_doubles},
        {"comparison statistics", test_comparison_statistics},
        {"seeded sizes and comparison bound", test_seeded_sizes_and_comparison_bound},
        {"presorted input takes linear comparisons", test_presorted_input_takes_linear_comparisons},
        {"ordered stretches stay stable", test_ordered_stretches_stay_stable},
        {"sort offsets match neighbors", test_sort_offsets_match_neighbors},
        {"late compound-key failure preserves rows", test_late_compound_key_failure_preserves_rows},
        {"wrong width preserves rows", test_wrong_width_preserves_rows},
        {"invalid non-key column preserves rows", test_invalid_non_key_column_preserves_rows},
        {"invalid NULLs preserve rows", test_invalid_nulls_preserve_rows},
        {"invalid singleton rejected", test_invalid_singleton_rejected},
        {"empty key still validates rows", test_empty_key_still_validates_rows},
        {"budgeted sort exact fit and stability", test_budgeted_sort_exact_fit_and_stability},
        {"cache runs match the whole sort", test_cache_runs_match_whole_sort},
        {"cache runs leave presorted input linear", test_cache_runs_leave_presorted_input_linear},
        {"cache runs fall back when bookkeeping does not fit", test_cache_runs_fall_back_when_bookkeeping_does_not_fit},
        {"budgeted scratch failure preserves input", test_budgeted_sort_scratch_failure_preserves_input},
        {"budgeted sort validates before scratch allocation", test_budgeted_sort_validates_before_scratch_allocation},
    });
}
