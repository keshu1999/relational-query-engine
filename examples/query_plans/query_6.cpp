#include "query_plans.hpp"
#include "witnessing.hpp"

#include "rqe/grouping/grouping.hpp"
#include "rqe/operator/in_stream.hpp"
#include "rqe/operator/sort.hpp"

#include <stdexcept>
#include <utility>
#include <vector>

namespace rqe::queries {

std::unique_ptr<Plan> make_query_6(std::unique_ptr<Plan> relation, const QueryOptions& options) {
    if (!relation) {
        throw std::invalid_argument("Query 6 requires an input relation");
    }
    constexpr std::size_t column_a = 0;
    constexpr std::size_t column_b = 1;
    const SortKey by_b_a{KeyColumn{column_b}, KeyColumn{column_a}};
    const SortKey by_b{KeyColumn{column_b}};
    const Grouping count_distinct_a = Grouping::aggregate({Aggregate::count(column_a, "count_distinct_a")});

    auto distinct = options.placement == Placement::InSort
        ? witnessed_in_sort(std::move(relation), options, by_b_a, Grouping::distinct())
        : witnessed_in_stream(witnessed_sort(std::move(relation), options, by_b_a), options, by_b_a, Grouping::distinct());
    // Rows sorted on (B, A) are also sorted on B, so the counting InStream needs no second sort.
    return witnessed_in_stream(std::move(distinct), options, by_b, count_distinct_a);
}

}
