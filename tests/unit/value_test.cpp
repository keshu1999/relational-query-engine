#include "rqe/data/value.hpp"
#include "rqe/execution/execution_context.hpp"

#include "common/test_helpers.hpp"

#include <cstdint>
#include <limits>
#include <new>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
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

void test_budgeted_string_accounting() {
    rqe::MemoryBudget budget{65536};
    std::string source(1024, 'x');
    {
        const rqe::Value value{source, budget};
        check_value(value, rqe::DataType::String, source);
        const auto& stored = std::get<rqe::ValueString>(value.storage());
        require(stored.get_allocator() == rqe::BudgetAllocator<char>{budget},
                "string did not retain its budget");
        require(budget.used_bytes() > stored.capacity() + 1,
                "string capacity, terminator, or allocation metadata was not charged");
        source[0] = 'z';
        require(stored.front() == 'x', "value borrowed its source string");
    }
    require(budget.used_bytes() == 0, "string destruction leaked its charge");
}

void test_budgeted_string_exhaustion() {
    rqe::MemoryBudget budget{65536};
    const std::string text(1024, 'x');
    const rqe::Value existing{text, budget};
    auto occupied = budget.reserve(budget.remaining_bytes());
    const auto used = budget.used_bytes();
    const auto peak = budget.peak_bytes();
    require_throws<std::bad_alloc>([&] {
        (void)rqe::Value{text, budget};
    }, "string construction ignored the exhausted budget");
    require(budget.used_bytes() == used && budget.peak_bytes() == peak,
            "rejected construction changed accounting");
    check_value(existing, rqe::DataType::String, text);
}

void test_clone_selects_destination_budget() {
    rqe::MemoryBudget first{65536};
    rqe::MemoryBudget second{65536};
    const std::string text(1024, 'x');
    const rqe::Value fixture{text};
    {
        const auto source = fixture.clone(first);
        const auto original_charge = first.used_bytes();
        require(original_charge > 0, "fixture clone remained unbudgeted");
        {
            const auto copy = source.clone(second);
            const auto& stored = std::get<rqe::ValueString>(copy.storage());
            check_value(copy, rqe::DataType::String, text);
            require(stored.get_allocator() == rqe::BudgetAllocator<char>{second},
                    "clone retained the source budget");
            require(second.used_bytes() > 0 && first.used_bytes() == original_charge,
                    "clone charged the wrong budget");
            require(stored.data() != std::get<rqe::ValueString>(source.storage()).data(),
                    "clone shared the source's character storage");
        }
        require(second.used_bytes() == 0 && first.used_bytes() == original_charge,
                "clone destruction affected source accounting");
    }
    require(first.used_bytes() == 0, "fixture clone leaked its charge");
    check_value(fixture, rqe::DataType::String, text);
}

void test_failed_clone_preserves_source() {
    rqe::MemoryBudget first{65536};
    rqe::MemoryBudget second{1};
    const std::string text(1024, 'x');
    const rqe::Value source{text, first};
    const auto charge = first.used_bytes();
    require_throws<std::bad_alloc>([&] {
        (void)source.clone(second);
    }, "clone ignored the destination budget");
    check_value(source, rqe::DataType::String, text);
    require(first.used_bytes() == charge && second.used_bytes() == 0 && second.peak_bytes() == 0,
            "failed clone changed source accounting or leaked a destination charge");
}

void test_clone_scalars_and_typed_nulls() {
    rqe::MemoryBudget budget{1};
    auto occupied = budget.reserve(1);
    check_value(rqe::Value{42}.clone(budget), rqe::DataType::Int64, std::int64_t{42});
    check_value(rqe::Value{3.5}.clone(budget), rqe::DataType::Double, 3.5);
    check_value(rqe::Value{true}.clone(budget), rqe::DataType::Boolean, true);
    for (const auto type : {rqe::DataType::Int64, rqe::DataType::Double,
                            rqe::DataType::Boolean, rqe::DataType::String}) {
        const auto copy = rqe::Value::null(type).clone(budget);
        require(copy.type() == type && copy.is_null(), "clone changed a typed NULL");
    }
    require(budget.used_bytes() == 1 && budget.peak_bytes() == 1,
            "scalar or NULL cloning allocated storage");
}

void test_string_views_and_embedded_nulls() {
    rqe::MemoryBudget budget{65536};
    std::string text(1024, 'x');
    text[400] = '\0';
    const std::string_view slice{text.data() + 100, 800};
    const rqe::Value fixture{slice};
    const rqe::Value value{slice, budget};
    check_value(fixture, rqe::DataType::String, slice);
    check_value(value, rqe::DataType::String, slice);
    check_value(value.clone(budget), rqe::DataType::String, slice);
    check_value(rqe::Value{std::string_view{}}, rqe::DataType::String, std::string_view{});
    const rqe::Value empty{std::string_view{}, budget};
    check_value(empty.clone(budget), rqe::DataType::String, std::string_view{});
}

void test_adopt_budgeted_string_storage() {
    rqe::MemoryBudget budget{65536};
    {
        rqe::ValueString text(1024, 'x', rqe::BudgetAllocator<char>{budget});
        const auto charge = budget.used_bytes();
        const auto peak = budget.peak_bytes();
        const auto* data = text.data();
        const rqe::Value value{std::move(text)};
        const auto& stored = std::get<rqe::ValueString>(value.storage());
        require(stored.data() == data && budget.used_bytes() == charge && budget.peak_bytes() == peak,
                "adopting a string allocated another character buffer");
        check_value(value, rqe::DataType::String, std::string(1024, 'x'));
    }
    require(budget.used_bytes() == 0, "adopted string leaked its charge");
}

void test_budgeted_value_copy_and_move() {
    rqe::MemoryBudget budget{65536};
    {
        const rqe::Value source{std::string(1024, 'x'), budget};
        const auto original_charge = budget.used_bytes();
        {
            auto copy = source;
            require(budget.used_bytes() > original_charge, "value copy escaped its source budget");
            const auto copied_charge = budget.used_bytes();
            const rqe::Value moved{std::move(copy)};
            require(budget.used_bytes() == copied_charge, "moving a value duplicated its charge");
            check_value(moved, rqe::DataType::String, std::string(1024, 'x'));
            check_value(source, rqe::DataType::String, std::string(1024, 'x'));
        }
        require(budget.used_bytes() == original_charge, "copy destruction changed source accounting");
    }
    require(budget.used_bytes() == 0, "copied or moved value leaked its charge");
}

void test_value_outlives_context() {
    const auto value = [] {
        rqe::ExecutionContext context{rqe::ExecutionOptions{65536, ".", 42, false}};
        return rqe::Value{std::string(1024, 'x'), context.memory()};
    }();
    const auto copy = value;
    check_value(copy, rqe::DataType::String, std::string(1024, 'x'));
    rqe::MemoryBudget destination{65536};
    {
        const auto cloned = value.clone(destination);
        check_value(cloned, rqe::DataType::String, std::string(1024, 'x'));
        require(destination.used_bytes() > 0, "late clone was not charged");
    }
    require(destination.used_bytes() == 0, "late clone leaked its destination charge");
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
        {"budgeted string accounting", test_budgeted_string_accounting},
        {"budgeted string exhaustion", test_budgeted_string_exhaustion},
        {"clone selects destination budget", test_clone_selects_destination_budget},
        {"failed clone preserves source", test_failed_clone_preserves_source},
        {"clone scalars and typed NULLs", test_clone_scalars_and_typed_nulls},
        {"string views and embedded NULLs", test_string_views_and_embedded_nulls},
        {"adopt budgeted string storage", test_adopt_budgeted_string_storage},
        {"budgeted value copy and move", test_budgeted_value_copy_and_move},
        {"value outlives context", test_value_outlives_context},
    });
}
