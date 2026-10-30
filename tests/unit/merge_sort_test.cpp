#include "rqe/sort/merge_sort.hpp"

#include "common/test_helpers.hpp"
#include "rqe/data/row.hpp"
#include "rqe/sort/sort_key.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <limits>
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

    for (std::size_t i = 0; i < actual.size(); ++i) {
        require(actual[i].column_count() == expected[i].column_count(), "sort changed row width");

        for (std::size_t j = 0; j < actual[i].column_count(); ++j) {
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
    ExecutionStats stats{11, 13, 17, 19, 23};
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
                if (null_order == NullOrder::First)
                    check_ids(rows, {1, 7, 3, 8, 2, 4, 6, 0, 5});
                else
                    check_ids(rows, {3, 8, 2, 4, 6, 0, 5, 1, 7});
            } else {
                if (null_order == NullOrder::First)
                    check_ids(rows, {1, 7, 0, 5, 6, 2, 4, 8, 3});
                else
                    check_ids(rows, {0, 5, 6, 2, 4, 8, 3, 1, 7});
            }
        }
    }
}

void test_comparison_statistics() {
    ExecutionStats stats{11, 13, 17, 19, 23};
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
        for (std::size_t i = 0; i < count; ++i) {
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

            for (std::size_t width = 1; width < count; width *= 2)
                ++levels;
            require(stats.row_comparisons <= count * levels,
                    "comparison count exceeds n * ceil(log2(n))");
            require(stats.row_comparisons == stats.key_column_comparisons,
                    "single-key comparisons must examine exactly one column");
        }
    }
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
        {"late compound-key failure preserves rows", test_late_compound_key_failure_preserves_rows},
        {"wrong width preserves rows", test_wrong_width_preserves_rows},
        {"invalid non-key column preserves rows", test_invalid_non_key_column_preserves_rows},
        {"invalid NULLs preserve rows", test_invalid_nulls_preserve_rows},
        {"invalid singleton rejected", test_invalid_singleton_rejected},
        {"empty key still validates rows", test_empty_key_still_validates_rows},
    });
}
