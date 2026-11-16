#include "rqe/sort/row_comparator.hpp"

#include "common/test_helpers.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cmath>
#include <limits>
#include <random>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <vector>

namespace {

using rqe::Column;
using rqe::DataType;
using rqe::ExecutionStats;
using rqe::KeyColumn;
using rqe::NullOrder;
using rqe::Row;
using rqe::RowComparator;
using rqe::Schema;
using rqe::SortDirection;
using rqe::SortKey;
using rqe::Value;
using rqe::test::check_rows;
using rqe::test::require;
using rqe::test::require_throws;

// A comparator-specific fixture whose instances each own the referenced statistics.
struct SingleKeyFixture {
    ExecutionStats stats{};
    RowComparator comparator;

    explicit SingleKeyFixture(
        DataType type,
        SortDirection direction = SortDirection::Ascending,
        NullOrder null_order = NullOrder::Last,
        bool nullable = false
    ) : comparator(
            Schema{std::vector<Column>{{"key", type, nullable}}},
            SortKey{KeyColumn{0, direction, null_order}}, stats
        ) {}
};

// Input values are independently listed in strictly increasing expected order.
void check_ascending_sequence(DataType type, const std::vector<Value>& values) {
    for (auto direction : {SortDirection::Ascending, SortDirection::Descending}) {
        SingleKeyFixture fixture{type, direction};
        for (std::size_t i = 0; i < values.size(); i++) {
            for (std::size_t j = 0; j < values.size(); j++) {
                int expected = i < j ? -1 : (i > j ? 1 : 0);
                if (direction == SortDirection::Descending) {
                    expected = -expected;
                }
                require(fixture.comparator.compare(Row{{values[i]}}, Row{{values[j]}}) == expected,
                        "single-key ordering differs from the independent expected sequence");
            }
        }
    }
}

void test_key_column_defaults() {
    static_assert(!std::is_default_constructible_v<KeyColumn>);
    static_assert(!std::is_convertible_v<std::size_t, KeyColumn>);
    const KeyColumn key{2};
    require(key.index == 2 && key.direction == SortDirection::Ascending &&
            key.null_order == NullOrder::Last, "incorrect key-column defaults");
}

void test_invalid_key_indexes() {
    const Schema schema{std::vector<Column>{{"id", DataType::Int64}}};
    ExecutionStats stats{3, 5, 7, 11, 13, {}};
    for (auto index : {std::size_t{1}, std::numeric_limits<std::size_t>::max()}) {
        require_throws<std::invalid_argument>([&] {
            const RowComparator comparator{schema, SortKey{KeyColumn{0}, KeyColumn{index}}, stats};
        }, "constructor must reject every out-of-range key, including later keys");
    }
    require_throws<std::invalid_argument>([&] {
        const RowComparator comparator{Schema{std::vector<Column>{}}, SortKey{KeyColumn{0}}, stats};
    }, "empty schema must reject a nonempty key");
    require(stats.rows_scanned == 3 && stats.row_comparisons == 5 &&
            stats.key_column_comparisons == 7 && stats.bytes_read == 11 && stats.bytes_written == 13,
            "constructor changed statistics");
}

void test_empty_sort_key() {
    ExecutionStats stats{};
    const RowComparator comparator{
        Schema{std::vector<Column>{{"id", DataType::Int64}}}, SortKey{}, stats
    };
    require(comparator.compare(Row{{Value{1}}}, Row{{Value{9}}}) == 0,
            "empty key must make different rows equivalent");
    require(!comparator(Row{{Value{9}}}, Row{{Value{1}}}), "empty key must never report less-than");
    require(stats.row_comparisons == 2 && stats.key_column_comparisons == 0,
            "empty key has incorrect comparison counts");

    const RowComparator empty_schema{Schema{std::vector<Column>{}}, SortKey{}, stats};
    require(empty_schema.compare(Row{}, Row{}) == 0, "zero-column rows must tie on an empty key");
}

void test_integer_extremes() {
    check_ascending_sequence(DataType::Int64, {
        Value{std::numeric_limits<std::int64_t>::min()}, Value{-1}, Value{0}, Value{1},
        Value{std::numeric_limits<std::int64_t>::max()},
    });
}

void test_finite_doubles_and_infinities() {
    check_ascending_sequence(DataType::Double, {
        Value{-std::numeric_limits<double>::infinity()},
        Value{-std::numeric_limits<double>::max()}, Value{-1.5}, Value{0.0}, Value{1.5},
        Value{std::numeric_limits<double>::max()}, Value{std::numeric_limits<double>::infinity()},
    });
}

void test_signed_zero_equivalence() {
    for (auto direction : {SortDirection::Ascending, SortDirection::Descending}) {
        SingleKeyFixture fixture{DataType::Double, direction};
        const Row negative{{Value{-0.0}}};
        const Row positive{{Value{0.0}}};
        require(fixture.comparator.compare(negative, positive) == 0 &&
                fixture.comparator.compare(positive, negative) == 0,
                "signed zeros must have equivalent sort keys");
        require(!fixture.comparator(negative, positive) && !fixture.comparator(positive, negative),
                "neither signed zero may sort before the other");
    }
}

void test_nan_ordering() {
    const double nan = std::numeric_limits<double>::quiet_NaN();
    for (auto direction : {SortDirection::Ascending, SortDirection::Descending}) {
        SingleKeyFixture fixture{DataType::Double, direction};
        const Row nan_row{{Value{nan}}};
        require(fixture.comparator.compare(nan_row, Row{{Value{-nan}}}) == 0,
                "all NaNs must tie regardless of sign");
        require(!fixture.comparator(nan_row, nan_row), "NaN must not sort before itself");
        for (double number : {-std::numeric_limits<double>::infinity(), -1.0, 0.0, 1.0,
                              std::numeric_limits<double>::infinity()}) {
            const Row numeric{{Value{number}}};
            const int expected = direction == SortDirection::Ascending ? 1 : -1;
            require(fixture.comparator.compare(nan_row, numeric) == expected,
                    "NaN must follow every non-NaN number in ascending order");
            require(fixture.comparator.compare(numeric, nan_row) == -expected,
                    "reversed NaN comparison has the wrong sign");
        }
    }
}

void test_booleans() {
    check_ascending_sequence(DataType::Boolean, {Value{false}, Value{true}});
}

void test_strings() {
    check_ascending_sequence(DataType::String, {
        Value{""}, Value{"A"}, Value{"a"}, Value{std::string{"a\0", 2}},
        Value{std::string{"a\0b", 3}}, Value{"aa"}, Value{"b"},
    });
    check_ascending_sequence(DataType::String, {
        Value{std::string(1000, 'x')}, Value{std::string(1000, 'x') + "a"},
        Value{std::string(1000, 'x') + "b"},
    });
}

void test_null_placement_independent_of_direction() {
    const std::vector<Value> values{
        Value{7}, Value{3.5}, Value{false}, Value{"Alice"},
    };
    for (const auto& value : values) {
        const Row null_row{{Value::null(value.type())}};
        const Row non_null{{value}};
        for (auto direction : {SortDirection::Ascending, SortDirection::Descending}) {
            for (auto null_order : {NullOrder::First, NullOrder::Last}) {
                SingleKeyFixture fixture{value.type(), direction, null_order, true};
                const int expected = null_order == NullOrder::First ? -1 : 1;
                require(fixture.comparator.compare(null_row, non_null) == expected,
                        "sort direction incorrectly reversed NULL placement");
                require(fixture.comparator.compare(non_null, null_row) == -expected,
                        "reversed NULL comparison has the wrong sign");
                require(fixture.comparator.compare(null_row, null_row) == 0, "two typed NULLs must tie");
                require(fixture.stats.row_comparisons == 3 && fixture.stats.key_column_comparisons == 3,
                        "NULL comparisons must be counted");
            }
        }
    }
}

void test_null_and_nan_are_distinct() {
    const Row null_row{{Value::null(DataType::Double)}};
    const Row nan_row{{Value{std::numeric_limits<double>::quiet_NaN()}}};
    for (auto direction : {SortDirection::Ascending, SortDirection::Descending}) {
        for (auto null_order : {NullOrder::First, NullOrder::Last}) {
            SingleKeyFixture fixture{DataType::Double, direction, null_order, true};
            const int expected = null_order == NullOrder::First ? -1 : 1;
            require(fixture.comparator.compare(null_row, nan_row) == expected &&
                    fixture.comparator.compare(nan_row, null_row) == -expected,
                    "NaN must be treated as a non-NULL value for NULL placement");
        }
    }
}

void test_compound_key_priority_and_directions() {
    ExecutionStats stats{};
    const RowComparator comparator{
        Schema{std::vector<Column>{
            {"id", DataType::Int64}, {"department", DataType::String}, {"salary", DataType::Int64},
        }},
        SortKey{KeyColumn{1}, KeyColumn{2, SortDirection::Descending}}, stats
    };
    const Row first{{Value{99}, Value{"CS"}, Value{90000}}};
    const Row second{{Value{1}, Value{"CS"}, Value{60000}}};
    require(comparator.compare(first, second) == -1, "secondary descending key was ignored");
    require(stats.row_comparisons == 1 && stats.key_column_comparisons == 2,
            "tied first key must cause examination of the second key");
    require(comparator.compare(first, Row{{Value{0}, Value{"Math"}, Value{100000}}}) == -1,
            "secondary key incorrectly overrode the first key");
    require(stats.row_comparisons == 2 && stats.key_column_comparisons == 3,
            "comparison must stop at the first differing key");
    require(comparator.compare(first, Row{{Value{-5}, Value{"CS"}, Value{90000}}}) == 0,
            "non-key columns must not break sort-key ties");
    require(stats.row_comparisons == 3 && stats.key_column_comparisons == 5,
            "fully tied compound keys have incorrect counts");
}

void test_null_ties_continue_to_next_key() {
    ExecutionStats stats{};
    const RowComparator comparator{
        Schema{std::vector<Column>{{"group", DataType::String, true}, {"id", DataType::Int64}}},
        SortKey{KeyColumn{0}, KeyColumn{1}}, stats
    };
    require(comparator.compare(
                Row{{Value::null(DataType::String), Value{1}}},
                Row{{Value::null(DataType::String), Value{2}}}) == -1,
            "two NULLs must continue comparison at the next key");
    require(stats.row_comparisons == 1 && stats.key_column_comparisons == 2,
            "NULL tie did not count both examined columns");
}

void test_nan_ties_continue_to_next_key() {
    ExecutionStats stats{};
    const RowComparator comparator{
        Schema{std::vector<Column>{{"score", DataType::Double}, {"id", DataType::Int64}}},
        SortKey{KeyColumn{0}, KeyColumn{1}}, stats
    };
    const double nan = std::numeric_limits<double>::quiet_NaN();
    require(comparator.compare(Row{{Value{nan}, Value{1}}}, Row{{Value{nan}, Value{2}}}) == -1,
            "two NaNs must continue comparison at the next key");
    require(stats.key_column_comparisons == 2, "NaN tie did not count both examined columns");
}

void test_wrong_row_width_rejected() {
    SingleKeyFixture fixture{DataType::Int64};
    const Row valid{{Value{1}}};
    for (const Row& invalid : {Row{}, Row{{Value{1}, Value{2}}}}) {
        require_throws<std::invalid_argument>([&] { (void)fixture.comparator.compare(invalid, valid); },
                                            "wrong left-row width must be rejected");
        require_throws<std::invalid_argument>([&] { (void)fixture.comparator.compare(valid, invalid); },
                                            "wrong right-row width must be rejected");
    }
    require(fixture.stats.row_comparisons == 0 && fixture.stats.key_column_comparisons == 0,
            "width rejection must happen before comparison counters advance");
}

void test_wrong_key_types_rejected() {
    SingleKeyFixture fixture{DataType::Int64};
    const Row valid{{Value{1}}};
    for (const auto& wrong : {Value{1.0}, Value{true}, Value{"1"}}) {
        const Row invalid{{wrong}};
        require_throws<std::invalid_argument>([&] { (void)fixture.comparator.compare(invalid, valid); },
                                            "wrong left-key type must be rejected");
        require_throws<std::invalid_argument>([&] { (void)fixture.comparator.compare(valid, invalid); },
                                            "wrong right-key type must be rejected");
        require_throws<std::invalid_argument>([&] { (void)fixture.comparator.compare(invalid, invalid); },
                                            "matching wrong types must still be checked against schema");
    }
    require(fixture.stats.key_column_comparisons == 0, "rejected values were counted as key comparisons");
}

void test_wrong_typed_null_rejected() {
    SingleKeyFixture fixture{DataType::Int64, SortDirection::Ascending, NullOrder::Last, true};
    const Row valid{{Value::null(DataType::Int64)}};
    const Row invalid{{Value::null(DataType::String)}};
    require_throws<std::invalid_argument>([&] { (void)fixture.comparator.compare(invalid, valid); },
                                        "wrong typed NULL on the left must be rejected");
    require_throws<std::invalid_argument>([&] { (void)fixture.comparator.compare(valid, invalid); },
                                        "wrong typed NULL on the right must be rejected");
}

void test_nonnullable_null_rejected() {
    for (const auto& value : {Value{1}, Value{1.5}, Value{false}, Value{"Alice"}}) {
        SingleKeyFixture fixture{value.type()};
        const Row null_row{{Value::null(value.type())}};
        const Row valid{{value}};
        require_throws<std::invalid_argument>([&] { (void)fixture.comparator.compare(null_row, valid); },
                                            "NULL on the left must be rejected for a non-nullable key");
        require_throws<std::invalid_argument>([&] { (void)fixture.comparator.compare(valid, null_row); },
                                            "NULL on the right must be rejected for a non-nullable key");
        require_throws<std::invalid_argument>([&] { (void)fixture.comparator.compare(null_row, null_row); },
                                            "correctly typed NULL must be rejected for a non-nullable key");
    }
}

void test_boolean_wrapper_and_counters() {
    SingleKeyFixture fixture{DataType::Int64};
    fixture.stats = ExecutionStats{3, 5, 7, 11, 13, {}};
    const Row low{{Value{1}}};
    const Row high{{Value{2}}};
    require(fixture.comparator(low, high), "Boolean wrapper must return true for left-before-right");
    require(!fixture.comparator(high, low), "Boolean wrapper must return false for left-after-right");
    require(!fixture.comparator(low, low), "Boolean wrapper must return false for ties");
    require(fixture.stats.row_comparisons == 8 && fixture.stats.key_column_comparisons == 10,
            "Boolean wrapper double-counted or reset comparisons");
    require(fixture.stats.rows_scanned == 3 && fixture.stats.bytes_read == 11 && fixture.stats.bytes_written == 13,
            "comparator changed unrelated statistics");
}

void test_owned_schema_and_key() {
    ExecutionStats stats{};
    const RowComparator comparator = [&] {
        Schema schema{std::vector<Column>{{"id", DataType::Int64}}};
        SortKey key{KeyColumn{0, SortDirection::Descending}};
        RowComparator result{schema, key, stats};
        schema = Schema{std::vector<Column>{}};
        key[0].index = 100;
        key[0].direction = SortDirection::Ascending;
        key.clear();
        return result;
    }();
    require(comparator.compare(Row{{Value{1}}}, Row{{Value{2}}}) == 1,
            "source mutation or destruction changed owned comparator configuration");
    require(stats.row_comparisons == 1, "comparator lost its reference to caller statistics");
}

void test_input_rows_unchanged() {
    SingleKeyFixture fixture{DataType::String};
    const std::vector<Row> rows{Row{{Value{std::string(1000, 'a')}}}, Row{{Value{std::string(1000, 'b')}}}};
    const auto expected = rows;
    require(fixture.comparator.compare(rows[0], rows[1]) == -1, "unexpected string order");
    check_rows(rows, expected);
}

void test_stable_sort_integration() {
    ExecutionStats stats{};
    const RowComparator comparator{
        Schema{std::vector<Column>{{"key", DataType::Int64}, {"payload", DataType::String}}},
        SortKey{KeyColumn{0}}, stats
    };
    std::vector<Row> rows{
        Row{{Value{2}, Value{"first two"}}}, Row{{Value{1}, Value{"first one"}}},
        Row{{Value{2}, Value{"second two"}}}, Row{{Value{1}, Value{"second one"}}},
    };
    std::stable_sort(rows.begin(), rows.end(), comparator);
    check_rows(rows, {
        Row{{Value{1}, Value{"first one"}}}, Row{{Value{1}, Value{"second one"}}},
        Row{{Value{2}, Value{"first two"}}}, Row{{Value{2}, Value{"second two"}}},
    });
    require(stats.row_comparisons > 0 && stats.row_comparisons == stats.key_column_comparisons,
            "standard-library comparator copies must update shared statistics");
}

void test_strict_weak_order_with_nan_and_null() {
    const double nan = std::numeric_limits<double>::quiet_NaN();
    const std::vector<Row> rows{
        Row{{Value::null(DataType::Double)}}, Row{{Value{-std::numeric_limits<double>::infinity()}}},
        Row{{Value{-1.0}}}, Row{{Value{-0.0}}}, Row{{Value{0.0}}}, Row{{Value{1.0}}},
        Row{{Value{std::numeric_limits<double>::infinity()}}}, Row{{Value{nan}}}, Row{{Value{-nan}}},
    };
    for (auto direction : {SortDirection::Ascending, SortDirection::Descending}) {
        for (auto null_order : {NullOrder::First, NullOrder::Last}) {
            SingleKeyFixture fixture{DataType::Double, direction, null_order, true};
            const auto& comparator = fixture.comparator;
            for (const auto& a : rows) {
                require(!comparator(a, a), "ordering is not irreflexive");
                for (const auto& b : rows) {
                    const int ab = comparator.compare(a, b);
                    require(ab == -comparator.compare(b, a), "comparison signs are not symmetric");
                    for (const auto& c : rows) {
                        const int bc = comparator.compare(b, c);
                        const int ac = comparator.compare(a, c);
                        if (ab < 0 && bc < 0) {
                            require(ac < 0, "less-than ordering is not transitive");
                        }
                        if (ab == 0 && bc == 0) {
                            require(ac == 0, "sort-key equivalence is not transitive");
                        }
                    }
                }
            }
        }
    }
}

}

// A four-column key over every type, mixing directions and NULL orders, so offsets meet every comparison rule.
Schema coded_schema() {
    return Schema{std::vector<Column>{{"a", DataType::Int64, true}, {"b", DataType::String, true},
                                      {"c", DataType::Double, true}, {"d", DataType::Boolean, true}}};
}

SortKey coded_key() {
    return SortKey{KeyColumn{0}, KeyColumn{1, SortDirection::Descending, NullOrder::First},
                   KeyColumn{2, SortDirection::Ascending, NullOrder::First}, KeyColumn{3, SortDirection::Descending}};
}

// Values drawn from small domains, so rows often share long key prefixes, with NULLs, NaN and both signed zeros.
Row coded_row(std::mt19937_64& rng) {
    const auto pick = [&](int n) { return static_cast<int>(rng() % static_cast<std::uint64_t>(n)); };
    const int a = pick(4);
    const int b = pick(5);
    const int c = pick(6);
    const int d = pick(3);
    const char* texts[] = {"", "a", "ab", "b"};
    const double doubles[] = {-0.0, 0.0, 1.5, std::nan(""), -2.0};
    return Row{{a == 3 ? Value::null(DataType::Int64) : Value{std::int64_t{a}},
                b == 4 ? Value::null(DataType::String) : Value{texts[b]},
                c == 5 ? Value::null(DataType::Double) : Value{doubles[c]},
                d == 2 ? Value::null(DataType::Boolean) : Value{d == 1}}};
}

void test_compare_from_reports_first_difference() {
    ExecutionStats stats{};
    const RowComparator comparator{coded_schema(), coded_key(), stats};
    const Row base{{Value{1}, Value{"x"}, Value{2.0}, Value{true}}};
    const Row rows[] = {Row{{Value{2}, Value{"x"}, Value{2.0}, Value{true}}}, Row{{Value{1}, Value{"w"}, Value{2.0}, Value{true}}},
                        Row{{Value{1}, Value{"x"}, Value{3.0}, Value{true}}}, Row{{Value{1}, Value{"x"}, Value{2.0}, Value{false}}}};
    std::size_t offset = 0;
    for (std::size_t position = 0; position < 4; position++) {
        require(comparator.compare_from(base, rows[position], 0, offset) != 0 && offset == position,
                "compare_from did not report the first differing key position");
    }
    require(comparator.compare(base, base) == 0 && comparator.compare_from(base, base, 0, offset) == 0 && offset == 4,
            "equal keys must report the key arity");
    const auto columns = stats.key_column_comparisons;
    require(comparator.compare_from(base, rows[3], 3, offset) == -1 && offset == 3 && stats.key_column_comparisons == columns + 1,
            "compare_from must start at the given position");
    require(comparator.key_arity() == 4, "key arity must count the key columns");
}

// Every coded comparison must order rows as a full comparison does and report the loser's offset against the winner.
void test_coded_comparisons_match_full_comparisons() {
    std::mt19937_64 rng{11};
    ExecutionStats stats{};
    const RowComparator comparator{coded_schema(), coded_key(), stats};
    std::size_t decided = 0;
    for (int trial = 0; trial < 20000; trial++) {
        std::vector<Row> rows{coded_row(rng), coded_row(rng), coded_row(rng)};
        std::stable_sort(rows.begin(), rows.begin() + 1 + static_cast<std::ptrdiff_t>(rng() % 3), comparator);
        const auto base = std::min_element(rows.begin(), rows.end(), comparator) - rows.begin();
        const Row& left = rows[(base + 1) % 3];
        const Row& right = rows[(base + 2) % 3];
        std::size_t left_offset = 0;
        std::size_t right_offset = 0;
        std::size_t expected_offset = 0;
        (void)comparator.compare_from(rows[base], left, 0, left_offset);
        (void)comparator.compare_from(rows[base], right, 0, right_offset);
        const int expected = comparator.compare_from(left, right, 0, expected_offset);
        const auto before = stats.offset_decided_comparisons;
        std::size_t loser_offset = 0;
        const int actual = comparator.compare_coded(left, left_offset, right, right_offset, loser_offset);
        decided += stats.offset_decided_comparisons - before;
        require(actual == expected, "a coded comparison ordered rows differently from a full comparison");
        require(loser_offset == expected_offset, "a coded comparison reported the wrong offset for its loser");
    }
    require(decided > 2000, "offsets settled too few of the coded comparisons");
}

void test_offsets_settle_comparisons_without_columns() {
    ExecutionStats stats{};
    const RowComparator comparator{coded_schema(), coded_key(), stats};
    const Row row{{Value{1}, Value{"x"}, Value{2.0}, Value{true}}};
    std::size_t loser = 0;
    require(comparator.compare_coded(row, 3, row, 1, loser) == -1 && loser == 1, "the larger offset must sort first");
    require(comparator.compare_coded(row, 0, row, 2, loser) == 1 && loser == 0, "the smaller offset must lose");
    require(comparator.compare_coded(row, 4, row, 4, loser) == 0 && loser == 4, "keys equal to the base must tie");
    require(stats.key_column_comparisons == 0 && stats.row_comparisons == 3 && stats.offset_decided_comparisons == 3,
            "offset-decided comparisons must count as row comparisons without reading columns");
    require(comparator.compare_coded(row, RowComparator::unknown_offset, row, 2, loser) == 0 && loser == 4 &&
            stats.key_column_comparisons == 4 && stats.offset_decided_comparisons == 3,
            "an unknown offset must compare every key column");
}

int main() {
    return rqe::test::run_tests({
        {"key column defaults", test_key_column_defaults},
        {"invalid key indexes", test_invalid_key_indexes},
        {"empty sort key", test_empty_sort_key},
        {"integer extremes", test_integer_extremes},
        {"finite doubles and infinities", test_finite_doubles_and_infinities},
        {"signed zero equivalence", test_signed_zero_equivalence},
        {"NaN ordering", test_nan_ordering},
        {"booleans", test_booleans},
        {"strings", test_strings},
        {"NULL placement independent of direction", test_null_placement_independent_of_direction},
        {"NULL and NaN are distinct", test_null_and_nan_are_distinct},
        {"compound key priority and directions", test_compound_key_priority_and_directions},
        {"NULL ties continue to next key", test_null_ties_continue_to_next_key},
        {"NaN ties continue to next key", test_nan_ties_continue_to_next_key},
        {"wrong row width rejected", test_wrong_row_width_rejected},
        {"wrong key types rejected", test_wrong_key_types_rejected},
        {"wrong typed NULL rejected", test_wrong_typed_null_rejected},
        {"non-nullable NULL rejected", test_nonnullable_null_rejected},
        {"Boolean wrapper and counters", test_boolean_wrapper_and_counters},
        {"owned schema and key", test_owned_schema_and_key},
        {"input rows unchanged", test_input_rows_unchanged},
        {"stable sort integration", test_stable_sort_integration},
        {"strict weak order with NaN and NULL", test_strict_weak_order_with_nan_and_null},
        {"compare from reports the first difference", test_compare_from_reports_first_difference},
        {"coded comparisons match full comparisons", test_coded_comparisons_match_full_comparisons},
        {"offsets settle comparisons without columns", test_offsets_settle_comparisons_without_columns},
    });
}
