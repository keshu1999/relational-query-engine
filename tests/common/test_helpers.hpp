#ifndef RQE_TESTS_COMMON_TEST_HELPERS_HPP
#define RQE_TESTS_COMMON_TEST_HELPERS_HPP

#include "rqe/data/value.hpp"
#include "rqe/data/row.hpp"

#include <cstddef>
#include <exception>
#include <initializer_list>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace rqe::test {

// These checks remain active when Release builds define NDEBUG.
inline void require(bool condition, const char* message)
{
    if (!condition) {
        throw std::runtime_error(message);
    }
}

template <typename Exception, typename Action>
void require_throws(Action&& action, const char* message)
{
    try {
        std::forward<Action>(action)();
    } catch (const Exception&) {
        return;
    }
    throw std::runtime_error(message);
}

// Like require_throws, but the error must also give the expected reason, so a failure for some other cause does not pass.
template <typename Exception, typename Action>
void require_throws_with(Action&& action, std::string_view reason, const char* message)
{
    try {
        std::forward<Action>(action)();
    } catch (const Exception& error) {
        if (std::string_view{error.what()}.find(reason) == std::string_view::npos) {
            throw std::runtime_error(std::string{message} + ", failing for another reason: " + error.what());
        }
        return;
    }
    throw std::runtime_error(message);
}

template <typename T>
void check_value(const Value& value, DataType type, const T& expected)
{
    require(value.type() == type, "incorrect declared type");
    require(!value.is_null(), "non-NULL value reported as NULL");
    if constexpr (std::is_convertible_v<const T&, std::string_view>) {
        const auto* stored = std::get_if<ValueString>(&value.storage());
        require(stored != nullptr, "incorrect variant alternative");
        require(std::string_view{stored->data(), stored->size()} == std::string_view{expected},
                "stored value differs from input");
    } else {
        const T* stored = std::get_if<T>(&value.storage());
        require(stored != nullptr, "incorrect variant alternative");
        require(*stored == expected, "stored value differs from input");
    }
}

// Exact storage comparison for test fixtures, not SQL equality semantics.
inline void check_row(const Row& actual, const Row& expected)
{
    require(actual.column_count() == expected.column_count(), "row width differs from expected");
    for (std::size_t i = 0; i < actual.column_count(); i++) {
        require(actual.value(i).type() == expected.value(i).type(), "row value type differs from expected");
        require(actual.value(i).storage() == expected.value(i).storage(), "row value differs from expected");
    }
}

inline void check_rows(const std::vector<Row>& actual, const std::vector<Row>& expected)
{
    require(actual.size() == expected.size(), "row count differs from expected");
    for (std::size_t i = 0; i < actual.size(); i++) {
        check_row(actual[i], expected[i]);
    }
}

// The piece repeated the given number of times, to build input of a chosen size.
inline std::string repeat(std::string_view piece, std::size_t times)
{
    std::string text;
    text.reserve(piece.size() * times);
    for (std::size_t i = 0; i < times; i++) {
        text += piece;
    }
    return text;
}

struct TestCase {
    const char* name;
    void (*run)();
};

inline int run_tests(std::initializer_list<TestCase> tests)
{
    int failures = 0;
    for (const auto& test : tests) {
        try {
            test.run();
            std::cout << "PASS: " << test.name << '\n';
        } catch (const std::exception& error) {
            failures++;
            std::cerr << "FAIL: " << test.name << ": " << error.what() << '\n';
        } catch (...) {
            failures++;
            std::cerr << "FAIL: " << test.name << ": unknown exception\n";
        }
    }
    return failures == 0 ? 0 : 1;
}

}

#endif
