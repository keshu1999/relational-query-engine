#include "rqe/data/row.hpp"
#include "rqe/execution/execution_context.hpp"

#include "common/test_helpers.hpp"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <new>
#include <stdexcept>
#include <string>
#include <variant>
#include <utility>
#include <vector>

namespace {

using rqe::test::require;

using rqe::test::require_throws;

using rqe::test::check_value;
using rqe::test::check_row;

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
    for (std::size_t i = 0; i < row.column_count(); i++) {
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

void test_empty_clone_needs_no_allocation() {
    rqe::MemoryBudget budget{1};
    auto occupied = budget.reserve(1);
    const auto copy = rqe::Row{}.clone(budget);
    require(copy.column_count() == 0, "empty clone gained columns");
    require(budget.used_bytes() == 1 && budget.peak_bytes() == 1,
            "empty clone allocated storage");
}

void test_clone_accounts_for_array_and_strings() {
    rqe::MemoryBudget budget{65536};
    std::string text(1024, 'x');
    text[400] = '\0';
    const rqe::Row source{{rqe::Value{42}, rqe::Value{text}, rqe::Value{3.5},
                           rqe::Value{false}, rqe::Value::null(rqe::DataType::String)}};
    {
        const auto copy = source.clone(budget);
        check_row(copy, source);
        const auto& stored = std::get<rqe::ValueString>(copy.value(1).storage());
        require(budget.used_bytes() > copy.column_count() * sizeof(rqe::Value) + stored.capacity() + 1,
                "clone did not charge both the value array and string buffer");
        require(stored.get_allocator() == rqe::BudgetAllocator<char>{budget},
                "cloned string uses the wrong budget");
        require(&copy.value(0) != &source.value(0), "clone shares the source value array");
        require(stored.data() != std::get<rqe::ValueString>(source.value(1).storage()).data(),
                "clone shares the source string buffer");
    }
    require(budget.used_bytes() == 0, "clone destruction leaked storage");
    check_value(source.value(1), rqe::DataType::String, text);
}

void test_clone_preserves_all_typed_nulls() {
    const rqe::Row source{{rqe::Value::null(rqe::DataType::Int64),
                           rqe::Value::null(rqe::DataType::Double),
                           rqe::Value::null(rqe::DataType::Boolean),
                           rqe::Value::null(rqe::DataType::String)}};
    rqe::MemoryBudget budget{4096};
    {
        const auto copy = source.clone(budget);
        check_row(copy, source);
        require(budget.used_bytes() > copy.column_count() * sizeof(rqe::Value),
                "NULL-only row did not charge its value array");
    }
    require(budget.used_bytes() == 0, "NULL-only clone leaked storage");
}

void test_clone_between_budgets() {
    const rqe::Row fixture{{rqe::Value{std::string(1024, 'x')}}};
    rqe::MemoryBudget first{65536};
    rqe::MemoryBudget second{65536};
    {
        const auto source = fixture.clone(first);
        const auto source_charge = first.used_bytes();
        {
            const auto copy = source.clone(second);
            check_row(copy, fixture);
            require(first.used_bytes() == source_charge && second.used_bytes() > 0,
                    "clone charged the wrong budget");
            require(std::get<rqe::ValueString>(copy.value(0).storage()).get_allocator()
                        == rqe::BudgetAllocator<char>{second},
                    "nested string retained its source budget");
        }
        require(second.used_bytes() == 0 && first.used_bytes() == source_charge,
                "clone cleanup affected the source budget");
    }
    require(first.used_bytes() == 0, "source destruction leaked its charge");
}

void test_clone_array_failure_preserves_output() {
    const rqe::Row source{{rqe::Value{42}}};
    rqe::Row output{{rqe::Value{"unchanged"}}};
    rqe::MemoryBudget budget{1};
    require_throws<std::bad_alloc>([&] {
        output = source.clone(budget);
    }, "row clone ignored the array allocation limit");
    require(budget.used_bytes() == 0 && budget.peak_bytes() == 0,
            "rejected array allocation changed accounting");
    check_value(output.value(0), rqe::DataType::String, std::string{"unchanged"});
    check_value(source.value(0), rqe::DataType::Int64, std::int64_t{42});
}

void test_clone_partial_string_failure_releases_storage() {
    const std::string text(1024, 'x');
    // Calibrate enough space for the two-value array and exactly one string,
    // without hardcoding allocator headers or a library-specific string capacity.
    rqe::MemoryBudget calibration{65536};
    std::size_t partial_charge;
    {
        rqe::RowStorage values{rqe::BudgetAllocator<rqe::Value>{calibration}};
        values.reserve(2);
        values.emplace_back(text, calibration);
        partial_charge = calibration.used_bytes();
    }
    require(calibration.used_bytes() == 0, "calibration leaked storage");

    const rqe::Row source{{rqe::Value{text}, rqe::Value{text}}};
    rqe::Row output{{rqe::Value{7}}};
    rqe::MemoryBudget budget{partial_charge + 1};
    auto occupied = budget.reserve(1);
    require_throws<std::bad_alloc>([&] {
        output = source.clone(budget);
    }, "clone should fail while allocating its second string");
    require(budget.peak_bytes() == budget.limit_bytes(),
            "failure did not occur after the first string was allocated");
    require(budget.used_bytes() == 1, "partial clone leaked its array or first string");
    check_value(output.value(0), rqe::DataType::Int64, std::int64_t{7});
    check_value(source.value(0), rqe::DataType::String, text);
    check_value(source.value(1), rqe::DataType::String, text);
}

void test_from_storage_preserves_allocations() {
    rqe::MemoryBudget array_budget{65536};
    rqe::MemoryBudget string_budget{65536};
    {
        rqe::RowStorage values{rqe::BudgetAllocator<rqe::Value>{array_budget}};
        values.reserve(8);
        values.emplace_back(std::string(1024, 'x'), string_budget);
        const auto* data = values.data();
        const auto* characters = std::get<rqe::ValueString>(values[0].storage()).data();
        const auto array_charge = array_budget.used_bytes();
        const auto string_charge = string_budget.used_bytes();
        const auto array_peak = array_budget.peak_bytes();
        const auto string_peak = string_budget.peak_bytes();
        const auto row = rqe::Row::from_storage(std::move(values));
        require(row.column_count() == 1 && &row.value(0) == data,
                "adoption copied the value array");
        const auto& stored = std::get<rqe::ValueString>(row.value(0).storage());
        require(stored.data() == characters
                    && stored.get_allocator() == rqe::BudgetAllocator<char>{string_budget},
                "adoption replaced the nested string or its allocator");
        require(array_budget.used_bytes() == array_charge && string_budget.used_bytes() == string_charge
                    && array_budget.peak_bytes() == array_peak && string_budget.peak_bytes() == string_peak,
                "adoption changed capacity charges or allocated temporary storage");
    }
    require(array_budget.used_bytes() == 0 && string_budget.used_bytes() == 0,
            "adopted storage leaked a charge");
}

void test_budgeted_row_copy_and_move() {
    const rqe::Row fixture{{rqe::Value{std::string(1024, 'x')}}};
    rqe::MemoryBudget budget{65536};
    {
        const auto source = fixture.clone(budget);
        const auto source_charge = budget.used_bytes();
        {
            auto copy = source;
            require(budget.used_bytes() > source_charge, "row copy escaped accounting");
            const auto copy_charge = budget.used_bytes();
            auto moved = std::move(copy);
            require(budget.used_bytes() == copy_charge, "row move duplicated storage charges");
            check_row(moved, fixture);
            moved = rqe::Row{};
            require(budget.used_bytes() == source_charge, "clearing moved output retained its storage");
        }
        check_row(source, fixture);
    }
    require(budget.used_bytes() == 0, "copy or move leaked row storage");
}

void test_row_outlives_context() {
    const rqe::Row fixture{{rqe::Value{std::string(1024, 'x')}}};
    const auto row = [&] {
        rqe::ExecutionContext context{rqe::ExecutionOptions{65536, ".", 42, false}};
        return fixture.clone(context.memory());
    }();
    check_row(row, fixture);
    const auto copy = row;
    check_row(copy, fixture);
    rqe::MemoryBudget destination{65536};
    {
        const auto cloned = row.clone(destination);
        check_row(cloned, fixture);
        require(destination.used_bytes() > 0, "late clone was not charged");
    }
    require(destination.used_bytes() == 0, "late clone leaked its charge");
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
        {"empty clone needs no allocation", test_empty_clone_needs_no_allocation},
        {"clone accounts for array and strings", test_clone_accounts_for_array_and_strings},
        {"clone preserves typed NULLs", test_clone_preserves_all_typed_nulls},
        {"clone between budgets", test_clone_between_budgets},
        {"clone array failure preserves output", test_clone_array_failure_preserves_output},
        {"partial clone failure releases storage", test_clone_partial_string_failure_releases_storage},
        {"from_storage preserves allocations", test_from_storage_preserves_allocations},
        {"budgeted row copy and move", test_budgeted_row_copy_and_move},
        {"row outlives context", test_row_outlives_context},
    });
}
