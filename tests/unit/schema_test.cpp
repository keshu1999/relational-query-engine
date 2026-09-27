#include "rqe/data/schema.hpp"

#include <exception>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {

void require(bool condition, const char* message)
{
    if (!condition) {
        throw std::runtime_error(message);
    }
}

void require_out_of_range(const rqe::Schema& schema, std::size_t index)
{
    try {
        (void)schema.column(index);
    } catch (const std::out_of_range&) {
        return;
    }
    throw std::runtime_error("invalid column index did not throw std::out_of_range");
}

void test_empty_schema()
{
    const rqe::Schema schema{std::vector<rqe::Column>{}};
    require(schema.column_count() == 0, "empty schema has columns");
    require_out_of_range(schema, 0);
}

void test_order_and_metadata()
{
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

void test_invalid_indexes()
{
    const rqe::Schema schema{std::vector<rqe::Column>{
        {"id", rqe::DataType::Int64}
    }};
    require(schema.column_count() == 1, "single-column schema has incorrect count");
    require_out_of_range(schema, schema.column_count());
    require_out_of_range(schema, 100);
    require_out_of_range(schema, std::numeric_limits<std::size_t>::max());
    require(schema.column(0).name == "id", "failed access changed the schema");
}

void test_owned_columns()
{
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

void test_moved_input()
{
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

}

int main()
{
    const struct Test {
        const char* name;
        void (*run)();
    } tests[] = {
        {"empty schema", test_empty_schema},
        {"column order and metadata", test_order_and_metadata},
        {"invalid indexes", test_invalid_indexes},
        {"owned columns", test_owned_columns},
        {"moved input", test_moved_input},
    };

    int failures = 0;
    for (const auto& test : tests) {
        try {
            test.run();
            std::cout << "PASS: " << test.name << '\n';
        } catch (const std::exception& error) {
            ++failures;
            std::cerr << "FAIL: " << test.name << ": " << error.what() << '\n';
        }
    }
    return failures == 0 ? 0 : 1;
}
