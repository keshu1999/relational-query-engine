#include "query_plans.hpp"
#include "witnessing.hpp"

#include "rqe/grouping/grouping.hpp"
#include "rqe/operator/in_stream.hpp"
#include "rqe/operator/sort.hpp"

#include <stdexcept>
#include <utility>
#include <vector>

namespace rqe::queries {

std::unique_ptr<Plan> make_query_5(std::unique_ptr<Plan> relation, const QueryOptions& options) {
    if (!relation) {
        throw std::invalid_argument("Query 5 requires an input relation");
    }
    constexpr std::size_t column_a = 0;
    constexpr std::size_t column_b = 1;
    const SortKey by_b{KeyColumn{column_b}};
    const std::vector<Aggregate> count_a{Aggregate::count(column_a, "count_a")};
    const auto check = WitnessCheck::grouping(by_b, count_a);

    if (options.placement == Placement::InSort) {
        return witness_operator(std::move(relation), options, check, [&](std::unique_ptr<Plan> input) {
            return std::make_unique<SortPlan>(std::move(input), by_b, Grouping::aggregate(count_a));
        });
    }
    auto sorted = witnessed_sort(std::move(relation), options, by_b);
    return witness_operator(std::move(sorted), options, check, [&](std::unique_ptr<Plan> input) {
        return std::make_unique<InStreamPlan>(std::move(input), by_b, Grouping::aggregate(count_a));
    });
}

}
