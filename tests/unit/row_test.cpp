#include "rqe/data/row.hpp"

#include "common/test_helpers.hpp"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {

using rqe::test::require;

using rqe::test::require_throws;

using rqe::test::check_value;

void test_empty_rows() {
    const rqe::Row default_row;
    const rqe::Row explicit_empty{std::vector<rqe::Value>{}};
    require(default_row.column_count() == 0, "default row is not empty");
    require(explicit_empty.column_count() == 0, "empty vector produced a nonempty row");
    require_throws<std::out_of_range>([&] {
            (void)default_row.value(0);
        },
        "invalid value index did not throw std::out_of_range"
    );
    require_throws<std::out_of_range>([&] {
            (void)explicit_empty.value(0);
        },
        "invalid value index did not throw std::out_of_range"
    );
}

void test_mixed_values() {
    const rqe::Row row{std::vector<rqe::Value>{
        rqe::Value{std::int64_t{42}},
        rqe::Value{std::string{"Alice"}},
        rqe::Value{3.5}, rqe::Value{false},
    }};
    require(row.column_count() == 4, "incorrect value count");
    check_value(row.value(0), rqe::DataType::Int64, std::int64_t{42});
    check_value(row.value(1), rqe::DataType::String, std::string{"Alice"});
    check_value(row.value(2), rqe::DataType::Double, 3.5);
    check_value(row.value(3), rqe::DataType::Boolean, false);
}

void test_typed_nulls() {
    const rqe::DataType types[] = {
        rqe::DataType::Int64,
        rqe::DataType::Double,
        rqe::DataType::Boolean,
        rqe::DataType::String,
    };
    std::vector<rqe::Value> values;
    for (auto type : types) {
        values.push_back(rqe::Value::null(type));
    }
    const rqe::Row row{std::move(values)};
    require(row.column_count() == 4, "typed NULL row lost values");
    for (std::size_t i = 0; i < row.column_count(); ++i) {
        require(row.value(i).type() == types[i], "NULL lost its declared type");
        require(row.value(i).is_null(), "NULL became non-NULL");
    }
}

void test_invalid_indexes() {
    const rqe::Row row{std::vector<rqe::Value>{
        rqe::Value{std::int64_t{7}}
    }};
    require_throws<std::out_of_range>([&] {
            (void)row.value(row.column_count());
        },
        "invalid value index did not throw std::out_of_range"
    );
    require_throws<std::out_of_range>([&] {
            (void)row.value(100);
        },
        "invalid value index did not throw std::out_of_range"
    );
    require_throws<std::out_of_range>([&] {
            (void)row.value(std::numeric_limits<std::size_t>::max());
        },
        "invalid value index did not throw std::out_of_range"
    );
    check_value(row.value(0), rqe::DataType::Int64, std::int64_t{7});
}

void test_owned_values() {
    std::vector<rqe::Value> values{rqe::Value{
        std::string(1000, 'x')
    }};
    const rqe::Row row{values};
    values[0] = rqe::Value{true};
    values.clear();
    require(row.column_count() == 1, "source mutation changed row size");
    check_value(row.value(0), rqe::DataType::String, std::string(1000, 'x'));

    const rqe::Row moved = [] {
        std::vector<rqe::Value> source{rqe::Value{std::string(1000, 'y')}};
        return rqe::Row{std::move(source)};
    }();
    require(moved.column_count() == 1, "moved input lost values");
    check_value(moved.value(0), rqe::DataType::String, std::string(1000, 'y'));
}

void test_output_assignment() {
    rqe::Row source{std::vector<rqe::Value>{
        rqe::Value{std::string{"Alice"}}
    }};
    rqe::Row output;
    output = source;
    source = rqe::Row{};
    require(output.column_count() == 1, "copy assignment lost values");
    check_value(output.value(0), rqe::DataType::String, std::string{"Alice"});

    rqe::Row next{std::vector<rqe::Value>{
        rqe::Value{std::int64_t{9}}, rqe::Value::null(rqe::DataType::String),
    }};
    output = std::move(next);
    require(output.column_count() == 2, "move assignment did not replace previous values");
    check_value(output.value(0), rqe::DataType::Int64, std::int64_t{9});
    require(output.value(1).is_null() && output.value(1).type() == rqe::DataType::String,
            "move assignment lost typed NULL");

    output = rqe::Row{};
    require(output.column_count() == 0, "empty assignment retained old values");
    require_throws<std::out_of_range>([&] {
            (void)output.value(0);
        },
        "invalid value index did not throw std::out_of_range"
    );
}

}

int main() {
    return rqe::test::run_tests({
        {"empty rows", test_empty_rows},
        {"mixed values and order", test_mixed_values},
        {"typed NULLs", test_typed_nulls},
        {"invalid indexes", test_invalid_indexes},
        {"owned values", test_owned_values},
        {"output assignment", test_output_assignment},
    });
}
