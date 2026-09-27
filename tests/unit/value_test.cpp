#include "rqe/data/value.hpp"

#include <exception>
#include <iostream>
#include <limits>
#include <stdexcept>

namespace {

// Unlike assert(), these checks remain active in Release builds.
void require(bool condition, const char* message)
{
    if (!condition) {
        throw std::runtime_error(message);
    }
}

template <typename T>
void check_value(const rqe::Value& value, rqe::DataType type, const T& expected)
{
    require(value.type() == type, "incorrect declared type");
    require(!value.is_null(), "non-NULL value reported as NULL");
    const T* stored = std::get_if<T>(&value.storage());
    require(stored != nullptr, "incorrect variant alternative");
    require(*stored == expected, "stored value differs from input");
}

void test_integers()
{
    int64_t numbers[] = {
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

void test_doubles()
{
    double numbers[] = {0.0, 3.14, -2.5};
    for (double number : numbers) {
        check_value(rqe::Value{number}, rqe::DataType::Double, number);
    }
}

void test_booleans()
{
    bool booleans[] = {false, true};
    for (bool flag : booleans) {
        check_value(rqe::Value{flag}, rqe::DataType::Boolean, flag);
    }
}

void test_strings()
{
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

void test_typed_nulls()
{
    rqe::DataType dataTypes[] = {
        rqe::DataType::Int64,
        rqe::DataType::Double,
        rqe::DataType::Boolean,
        rqe::DataType::String
    };
    for (rqe::DataType type : dataTypes) {
        const rqe::Value value = rqe::Value::null(type);
        require(value.type() == type, "NULL lost its declared type");
        require(value.is_null(), "NULL reported as a non-NULL value");
        require(std::holds_alternative<std::monostate>(value.storage()),
                "NULL storage is not monostate");
    }
}

}

int main()
{
    const struct Test {
        const char* name;
        void (*run)();
    } tests[] = {
        {"integers", test_integers},
        {"doubles", test_doubles},
        {"booleans", test_booleans},
        {"strings", test_strings},
        {"typed NULLs", test_typed_nulls},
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
