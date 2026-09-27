#ifndef RQE_TESTS_COMMON_TEST_HELPERS_HPP
#define RQE_TESTS_COMMON_TEST_HELPERS_HPP

#include "rqe/data/value.hpp"

#include <exception>
#include <initializer_list>
#include <iostream>
#include <stdexcept>
#include <utility>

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

template <typename T>
void check_value(const Value& value, DataType type, const T& expected)
{
    require(value.type() == type, "incorrect declared type");
    require(!value.is_null(), "non-NULL value reported as NULL");
    const T* stored = std::get_if<T>(&value.storage());
    require(stored != nullptr, "incorrect variant alternative");
    require(*stored == expected, "stored value differs from input");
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
            ++failures;
            std::cerr << "FAIL: " << test.name << ": " << error.what() << '\n';
        } catch (...) {
            ++failures;
            std::cerr << "FAIL: " << test.name << ": unknown exception\n";
        }
    }
    return failures == 0 ? 0 : 1;
}

}

#endif
