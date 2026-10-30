#include "rqe/data/column.hpp"

#include "common/test_helpers.hpp"

#include <string>
#include <type_traits>

namespace {

using rqe::test::require;

void test_default_construction_disabled() {
    static_assert(!std::is_default_constructible_v<rqe::Column>,
                  "Column must require a name and type");
}

void test_name_only_construction_disabled() {
    static_assert(!std::is_constructible_v<rqe::Column, std::string>,
                  "Column must not accept a name without a type");
}

void test_metadata_and_defaults() {
    const rqe::Column id{"student_id", rqe::DataType::Int64};
    require(id.name == "student_id", "column name was not preserved");
    require(id.type == rqe::DataType::Int64, "column type was not preserved");
    require(!id.nullable, "columns must default to non-nullable");
}

void test_explicit_nullability() {
    const rqe::Column name{"name", rqe::DataType::String, true};
    require(name.name == "name", "nullable column name was not preserved");
    require(name.type == rqe::DataType::String, "nullable column type was not preserved");
    require(name.nullable, "explicit nullable flag was not preserved");

    const rqe::Column active{"active", rqe::DataType::Boolean, false};
    require(!active.nullable, "explicit non-nullable flag was not preserved");
}

void test_name_ownership() {
    std::string source{"score"};
    const rqe::Column score{source, rqe::DataType::Double};
    source[0] = 'X';
    require(score.name == "score", "column must own its name");
}

}

int main() {
    return rqe::test::run_tests({
        {"default construction disabled", test_default_construction_disabled},
        {"name-only construction disabled", test_name_only_construction_disabled},
        {"metadata and default nullability", test_metadata_and_defaults},
        {"explicit nullability", test_explicit_nullability},
        {"name ownership", test_name_ownership},
    });
}
