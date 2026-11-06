#include "query_plans.hpp"
#include "generated_relation.hpp"
#include "witnessing.hpp"

#include "rqe/execution/budget_allocator.hpp"

#include <cstdint>
#include <string>
#include <utility>

namespace rqe::queries {

namespace {

// splitmix64, so random keys and payload lengths are a pure function of the row number.
std::uint64_t mix(std::uint64_t value) {
    value += 0x9e3779b97f4a7c15ULL;
    value = (value ^ (value >> 30)) * 0xbf58476d1ce4e5b9ULL;
    value = (value ^ (value >> 27)) * 0x94d049bb133111ebULL;
    return value ^ (value >> 31);
}

Value generated_key(std::uint64_t i, std::uint64_t rows, KeyDistribution distribution) {
    switch (distribution) {
        case KeyDistribution::Ascending:
            return Value{static_cast<std::int64_t>(i)};
        case KeyDistribution::Descending:
            return Value{static_cast<std::int64_t>(rows - 1 - i)};
        case KeyDistribution::Duplicates:
            return Value{static_cast<std::int64_t>(mix(i) % 10)};
        case KeyDistribution::Constant:
            return Value{std::int64_t{7}};
        case KeyDistribution::Nulls:
            if (i % 4 == 0) {
                return Value::null(DataType::Int64);
            }
            break;
        case KeyDistribution::Random:
            break;
    }
    return Value{static_cast<std::int64_t>(mix(i) >> 24)};
}

}

Schema sort_relation_schema() {
    return Schema{{{"key", DataType::Int64, true}, {"seq", DataType::Int64}, {"payload", DataType::String}}};
}

std::unique_ptr<Plan> generated_sort_relation(std::uint64_t rows, KeyDistribution distribution) {
    return std::make_unique<GeneratedRelationPlan>(sort_relation_schema(), rows,
                                                   [rows, distribution](std::uint64_t i, MemoryBudget& budget) {
        RowStorage values{BudgetAllocator<Value>{budget}};
        values.reserve(3);
        values.push_back(generated_key(i, rows, distribution));
        values.emplace_back(static_cast<std::int64_t>(i));
        const std::size_t length = 20 + static_cast<std::size_t>(mix(~i) % 41);
        values.emplace_back(std::string(length, static_cast<char>('a' + i % 26)), budget);
        return Row::from_storage(std::move(values));
    });
}

SortKey sort_relation_key(bool compound) {
    SortKey key{KeyColumn{0}};
    if (compound) {
        key.emplace_back(1, SortDirection::Descending);
    }
    return key;
}

std::unique_ptr<Plan> make_sort(std::unique_ptr<Plan> relation, bool compound, const QueryOptions& options) {
    return witnessed_sort(std::move(relation), options, sort_relation_key(compound));
}

}
