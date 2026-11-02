#include "rqe/data/schema.hpp"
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

void test_empty_schema() {
    const rqe::Schema schema{std::vector<rqe::Column>{}};
    require(schema.column_count() == 0, "empty schema has columns");
    require_throws<std::out_of_range>([&] {
            (void)schema.column(0);
        },
        "invalid column index did not throw std::out_of_range"
    );
}

void test_order_and_metadata() {
    const rqe::Schema schema{std::vector<rqe::Column>{
        {"id", rqe::DataType::Int64},
        {"name", rqe::DataType::String, true},
        {"score", rqe::DataType::Double},
        {"active", rqe::DataType::Boolean, true},
    }};
    require(schema.column_count() == 4, "incorrect column count");

    const auto& id = schema.column(0);
    require(id.name == "id" && id.type == rqe::DataType::Int64 && !id.nullable,
            "first column metadata changed");
    const auto& name = schema.column(1);
    require(name.name == "name" && name.type == rqe::DataType::String && name.nullable,
            "second column metadata changed");
    const auto& score = schema.column(2);
    require(score.name == "score" && score.type == rqe::DataType::Double && !score.nullable,
            "third column metadata changed");
    const auto& active = schema.column(3);
    require(active.name == "active" && active.type == rqe::DataType::Boolean && active.nullable,
            "last column metadata changed");
}

void test_invalid_indexes() {
    const rqe::Schema schema{std::vector<rqe::Column>{
        {"id", rqe::DataType::Int64}
    }};
    require(schema.column_count() == 1, "single-column schema has incorrect count");
    require_throws<std::out_of_range>([&] {
            (void)schema.column(schema.column_count());
        },
        "invalid column index did not throw std::out_of_range"
    );
    require_throws<std::out_of_range>([&] {
            (void)schema.column(100);
        },
        "invalid column index did not throw std::out_of_range"
    );
    require_throws<std::out_of_range>([&] {
            (void)schema.column(std::numeric_limits<std::size_t>::max());
        },
        "invalid column index did not throw std::out_of_range"
    );
    require(schema.column(0).name == "id", "failed access changed the schema");
}

void test_owned_columns() {
    std::vector<rqe::Column> columns{
        {"id", rqe::DataType::Int64}
    };
    const rqe::Schema schema{columns};
    columns[0] = {"replacement", rqe::DataType::String, true};
    columns.clear();

    require(schema.column_count() == 1, "source mutation changed column count");
    const auto& column = schema.column(0);
    require(column.name == "id" && column.type == rqe::DataType::Int64 && !column.nullable,
            "schema does not own its column metadata");
}

void test_moved_input() {
    const rqe::Schema schema = [] {
        std::vector<rqe::Column> columns{
            {std::string(1000, 'x'), rqe::DataType::String, true}
        };
        return rqe::Schema{std::move(columns)};
    }();

    require(schema.column_count() == 1, "moved input lost columns");
    require(schema.column(0).name == std::string(1000, 'x'),
            "column name did not survive source destruction");
    require(schema.column(0).type == rqe::DataType::String && schema.column(0).nullable,
            "moved input lost metadata");
}

void test_validate_empty_row() {
    const rqe::Schema schema{std::vector<rqe::Column>{}};
    schema.validate(rqe::Row{});
}

void test_validate_matching_values() {
    bool nullables[] = {false, true};
    const rqe::Row row{std::vector<rqe::Value>{
        rqe::Value{42},
        rqe::Value{3.5},
        rqe::Value{false},
        rqe::Value{"Alice"},
    }};
    for (bool nullable : nullables) {
        const rqe::Schema schema{std::vector<rqe::Column>{
            {"id", rqe::DataType::Int64, nullable},
            {"score", rqe::DataType::Double, nullable},
            {"active", rqe::DataType::Boolean, nullable},
            {"name", rqe::DataType::String, nullable},
        }};
        schema.validate(row);
    }
}

void test_validate_too_few_values() {
    const rqe::Schema schema{std::vector<rqe::Column>{
        {"id", rqe::DataType::Int64},
        {"name", rqe::DataType::String, true},
    }};
    const rqe::Row short_row{std::vector<rqe::Value>{
        rqe::Value{42}
    }};
    require_throws<std::invalid_argument>([&] {
            schema.validate(short_row);
        },
        "missing nullable column must still be rejected"
    );
    require_throws<std::invalid_argument>([&] {
            schema.validate(rqe::Row{});
        },
        "empty row must be rejected by a nonempty schema"
    );
}

void test_validate_too_many_values() {
    const rqe::Schema schema{std::vector<rqe::Column>{
        {"id", rqe::DataType::Int64}
    }};
    const rqe::Row extra_row{std::vector<rqe::Value>{
        rqe::Value{42},
        rqe::Value{"Alice"}
    }};
    require_throws<std::invalid_argument>([&] {
            schema.validate(extra_row);
        },"extra values must be rejected"
    );

    const rqe::Schema empty_schema{std::vector<rqe::Column>{}};
    require_throws<std::invalid_argument>([&] {
            empty_schema.validate(extra_row);
        },
        "nonempty row must be rejected by an empty schema"
    );
}

void test_validate_wrong_value_types() {
    const rqe::Schema schema{std::vector<rqe::Column>{
        {"id", rqe::DataType::Int64},
        {"score", rqe::DataType::Double},
        {"active", rqe::DataType::Boolean},
        {"name", rqe::DataType::String},
    }};
    const std::vector<rqe::Value> matching{
        rqe::Value{42},
        rqe::Value{3.5},
        rqe::Value{true},
        rqe::Value{"Alice"},
    };
    for (std::size_t i = 0; i < matching.size(); i++) {
        for (const auto& replacement : matching) {
            if (replacement.type() == matching[i].type()) {
                continue;
            }
            auto values = matching;
            values[i] = replacement;
            const rqe::Row row{std::move(values)};
            require_throws<std::invalid_argument>([&] {
                    schema.validate(row);
                },
                "wrong value type must be rejected without implicit conversion"
            );
        }
    }
}

void test_validate_matching_typed_nulls() {
    const rqe::Schema schema{std::vector<rqe::Column>{
        {"id", rqe::DataType::Int64, true},
        {"score", rqe::DataType::Double, true},
        {"active", rqe::DataType::Boolean, true},
        {"name", rqe::DataType::String, true},
    }};
    const rqe::Row row{std::vector<rqe::Value>{
        rqe::Value::null(rqe::DataType::Int64),
        rqe::Value::null(rqe::DataType::Double),
        rqe::Value::null(rqe::DataType::Boolean),
        rqe::Value::null(rqe::DataType::String),
    }};
    schema.validate(row);
}

void test_validate_wrong_typed_nulls() {
    const rqe::DataType types[]{
        rqe::DataType::Int64,
        rqe::DataType::Double,
        rqe::DataType::Boolean,
        rqe::DataType::String,
    };
    for (auto expected : types) {
        const rqe::Schema schema{std::vector<rqe::Column>{
            {"value", expected, true}
        }};
        for (auto actual : types) {
            if (actual == expected) {
                continue;
            }
            const rqe::Row row{std::vector<rqe::Value>{
                rqe::Value::null(actual)
            }};
            require_throws<std::invalid_argument>([&] {
                    schema.validate(row);
                },
                "nullable column must reject a NULL with the wrong declared type"
            );
        }
    }
}

void test_validate_null_in_nonnullable_columns() {
    const rqe::Schema schema{std::vector<rqe::Column>{
        {"id", rqe::DataType::Int64},
        {"score", rqe::DataType::Double},
        {"active", rqe::DataType::Boolean},
        {"name", rqe::DataType::String},
    }};
    const std::vector<rqe::Value> matching{
        rqe::Value{42},
        rqe::Value{3.5},
        rqe::Value{true},
        rqe::Value{"Alice"},
    };
    for (std::size_t i = 0; i < matching.size(); i++) {
        auto values = matching;
        values[i] = rqe::Value::null(schema.column(i).type);
        const rqe::Row row{std::move(values)};
        require_throws<std::invalid_argument>([&] {
                schema.validate(row);
            },
            "non-nullable column must reject a correctly typed NULL"
        );
    }
}

void test_validate_mixed_nullability_and_reuse() {
    const rqe::Schema schema{std::vector<rqe::Column>{
        {"id", rqe::DataType::Int64},
        {"name", rqe::DataType::String, true},
    }};
    const rqe::Row valid{std::vector<rqe::Value>{
        rqe::Value{42},
        rqe::Value::null(rqe::DataType::String),
    }};
    const rqe::Row invalid{std::vector<rqe::Value>{
        rqe::Value::null(rqe::DataType::Int64),
        rqe::Value{"Alice"},
    }};
    schema.validate(valid);
    require_throws<std::invalid_argument>([&] {
            schema.validate(invalid);
        },
        "nullable column must not allow NULL in another, non-nullable column"
    );
    schema.validate(valid);

    require(valid.column_count() == 2 && invalid.column_count() == 2,
            "validation changed row width");
    rqe::test::check_value(valid.value(0), rqe::DataType::Int64, std::int64_t{42});
    require(valid.value(1).is_null() && valid.value(1).type() == rqe::DataType::String,
            "successful validation changed a typed NULL");
    require(invalid.value(0).is_null() && invalid.value(0).type() == rqe::DataType::Int64,
            "failed validation changed a typed NULL");
    rqe::test::check_value(invalid.value(1), rqe::DataType::String, std::string{"Alice"});
    require(schema.column_count() == 2 && !schema.column(0).nullable && schema.column(1).nullable,
            "validation changed schema width or nullability");
}

}

int main() {
    return rqe::test::run_tests({
        {"empty schema", test_empty_schema},
        {"column order and metadata", test_order_and_metadata},
        {"invalid indexes", test_invalid_indexes},
        {"owned columns", test_owned_columns},
        {"moved input", test_moved_input},
        {"validate empty row", test_validate_empty_row},
        {"validate matching values", test_validate_matching_values},
        {"validate too few values", test_validate_too_few_values},
        {"validate too many values", test_validate_too_many_values},
        {"validate wrong value types", test_validate_wrong_value_types},
        {"validate matching typed NULLs", test_validate_matching_typed_nulls},
        {"validate wrong typed NULLs", test_validate_wrong_typed_nulls},
        {"validate NULL in non-nullable columns", test_validate_null_in_nonnullable_columns},
        {"validate mixed nullability and reuse", test_validate_mixed_nullability_and_reuse},
    });
}
