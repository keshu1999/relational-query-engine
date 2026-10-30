#include "rqe/data/value.hpp"

#include "common/test_helpers.hpp"

#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <variant>

namespace {

using rqe::test::require;

using rqe::test::check_value;
using rqe::test::require_throws;

void test_integer_literal_construction() {
    check_value(rqe::Value{42}, rqe::DataType::Int64, std::int64_t{42});
    check_value(rqe::Value{-42}, rqe::DataType::Int64, std::int64_t{-42});
    check_value(rqe::Value{0}, rqe::DataType::Int64, std::int64_t{0});

    for (int number : {std::numeric_limits<int>::min(), std::numeric_limits<int>::max()}) {
        check_value(rqe::Value{number}, rqe::DataType::Int64,
                    static_cast<std::int64_t>(number));
    }
}

void test_string_literal_construction() {
    check_value(rqe::Value("Alice"), rqe::DataType::String, std::string{"Alice"});
    check_value(rqe::Value{"Alice"}, rqe::DataType::String, std::string{"Alice"});
    check_value(rqe::Value{""}, rqe::DataType::String, std::string{});

    char source[] = "Alice";
    const rqe::Value value{source};
    source[0] = 'X';
    check_value(value, rqe::DataType::String, std::string{"Alice"});
}

void test_null_c_string_rejection() {
    const char* null_string = nullptr;
    require_throws<std::invalid_argument>([&] {
        (void)rqe::Value{null_string};
    }, "null C string must throw std::invalid_argument");
}

void test_nullptr_literal_rejection() {
    require_throws<std::invalid_argument>([] {
        (void)rqe::Value{nullptr};
    }, "nullptr literal must throw std::invalid_argument");
}

void test_integers() {
    std::int64_t numbers[] = {
        std::int64_t{0},
        std::int64_t{42},
        std::int64_t{-42},
        std::numeric_limits<std::int64_t>::min(),
        std::numeric_limits<std::int64_t>::max()
    };
    for (std::int64_t number : numbers) {
        check_value(rqe::Value{number},
            rqe::DataType::Int64, number);
    }
}

void test_doubles() {
    double numbers[] = {0.0, 3.14, -2.5};
    for (double number : numbers) {
        check_value(rqe::Value{number}, rqe::DataType::Double, number);
    }
}

void test_booleans() {
    bool booleans[] = {false, true};
    for (bool flag : booleans) {
        check_value(rqe::Value{flag}, rqe::DataType::Boolean, flag);
    }
}

void test_unrelated_object_pointers_rejected() {
    static_assert(!std::is_constructible_v<rqe::Value, int*>,
                  "int pointers must not become Boolean values");
    static_assert(!std::is_constructible_v<rqe::Value, const int*>,
                  "const int pointers must not become Boolean values");
    static_assert(!std::is_constructible_v<rqe::Value, bool*>,
                  "bool pointers must not become Boolean values");
    static_assert(!std::is_constructible_v<rqe::Value, void*>,
                  "void pointers must not become Boolean values");
    static_assert(!std::is_constructible_v<rqe::Value, const void*>,
                  "const void pointers must not become Boolean values");
}

void test_function_pointers_rejected() {
    using FunctionPointer = void (*)();
    static_assert(!std::is_constructible_v<rqe::Value, FunctionPointer>,
                  "function pointers must not become Boolean values");
}

void test_constrained_boolean_construction() {
    static_assert(std::is_constructible_v<rqe::Value, bool>);
    static_assert(std::is_constructible_v<rqe::Value, bool&>);
    static_assert(std::is_constructible_v<rqe::Value, const bool&>);
    static_assert(!std::is_convertible_v<bool, rqe::Value>,
                  "Boolean construction must remain explicit");

    check_value(rqe::Value{true}, rqe::DataType::Boolean, true);
    check_value(rqe::Value{false}, rqe::DataType::Boolean, false);
    bool flag = true;
    const rqe::Value snapshot{flag};
    flag = false;
    check_value(snapshot, rqe::DataType::Boolean, true);
    check_value(rqe::Value{flag}, rqe::DataType::Boolean, false);
    const bool constant_flag = true;
    check_value(rqe::Value{constant_flag}, rqe::DataType::Boolean, true);
}

void test_strings() {
    std::string strings[] = {
        std::string{},
        std::string{"Alice"},
        std::string(1000, 'x'),
        std::string{"a\0b", 3}
    };
    for (const std::string& text : strings) {
        check_value(rqe::Value{text}, rqe::DataType::String, text);
    }

    std::string source{"original"};
    const rqe::Value value{source};
    source[0] = 'X';
    check_value(value, rqe::DataType::String, std::string{"original"});
}

void test_typed_nulls() {
    rqe::DataType data_types[] = {
        rqe::DataType::Int64,
        rqe::DataType::Double,
        rqe::DataType::Boolean,
        rqe::DataType::String
    };
    for (rqe::DataType type : data_types) {
        const rqe::Value value = rqe::Value::null(type);
        require(value.type() == type, "NULL lost its declared type");
        require(value.is_null(), "NULL reported as a non-NULL value");
        require(std::holds_alternative<std::monostate>(value.storage()),
                "NULL storage is not monostate");
    }
}

}

int main() {
    return rqe::test::run_tests({
        {"integer literal construction", test_integer_literal_construction},
        {"string literal construction", test_string_literal_construction},
        {"null C string rejection", test_null_c_string_rejection},
        {"nullptr literal rejection", test_nullptr_literal_rejection},
        {"integers", test_integers},
        {"doubles", test_doubles},
        {"booleans", test_booleans},
        {"unrelated object pointers rejected", test_unrelated_object_pointers_rejected},
        {"function pointers rejected", test_function_pointers_rejected},
        {"constrained Boolean construction", test_constrained_boolean_construction},
        {"strings", test_strings},
        {"typed NULLs", test_typed_nulls},
    });
}
