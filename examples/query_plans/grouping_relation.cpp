#include "query_plans.hpp"
#include "generated_relation.hpp"

#include "rqe/execution/budget_allocator.hpp"

#include <stdexcept>
#include <string>
#include <utility>

namespace rqe::queries {

namespace {

Value a_value(std::int64_t value) {
    return Value{value};
}

Value null_a() {
    return Value::null(DataType::Int64);
}

Value null_b() {
    return Value::null(DataType::String);
}

}

Schema grouping_relation_schema() {
    return Schema{{{"A", DataType::Int64, true}, {"B", DataType::String, true}}};
}

std::vector<Row> grouping_relation_fixture() {
    return {
        Row{{a_value(1), Value{"x"}}}, Row{{null_a(), Value{"y"}}}, Row{{a_value(4), Value{"w"}}},
        Row{{a_value(2), Value{"x"}}}, Row{{a_value(3), null_b()}}, Row{{a_value(1), Value{"x"}}},
        Row{{null_a(), Value{"y"}}}, Row{{a_value(4), Value{"w"}}}, Row{{null_a(), Value{"x"}}},
        Row{{a_value(5), Value{"z"}}}, Row{{null_a(), null_b()}}, Row{{a_value(3), null_b()}},
        Row{{a_value(4), Value{"w"}}},
    };
}

std::unique_ptr<Plan> generated_grouping_relation(std::uint64_t rows, std::uint64_t groups) {
    if (groups == 0) {
        throw std::invalid_argument("Generated relation requires at least one group");
    }
    return std::make_unique<GeneratedRelationPlan>(grouping_relation_schema(), rows,
                                                   [groups](std::uint64_t i, MemoryBudget& budget) {
        const std::uint64_t group = (i * 7919) % groups;
        RowStorage values{BudgetAllocator<Value>{budget}};
        values.reserve(2);
        if (i % 5 == 0 || group == 0) {
            values.push_back(null_a());
        } else {
            values.emplace_back(static_cast<std::int64_t>((i * 31) % 50));
        }
        if (i % 19 == 0) {
            values.push_back(null_b());
        } else {
            values.emplace_back("b" + std::to_string(group), budget);
        }
        return Row::from_storage(std::move(values));
    });
}

}
