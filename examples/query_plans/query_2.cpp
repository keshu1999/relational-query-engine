#include "query_plans.hpp"
#include "witnessing.hpp"

#include <stdexcept>
#include <utility>

namespace rqe::queries {

std::unique_ptr<Plan> make_query_2(std::unique_ptr<Plan> students, std::unique_ptr<Plan> enrollment,
                                   const QueryOptions& options) {
    if (!students || !enrollment) {
        throw std::invalid_argument("Query 2 requires the students and enrollment relations");
    }
    constexpr std::size_t year = 2;
    constexpr std::size_t grade = 2;
    const auto juniors = column_equals(year, Value{"junior"}, students->schema());
    const auto d_grades = column_equals(grade, Value{"D"}, enrollment->schema());
    const SortKey by_id{KeyColumn{0}};
    // Filtering first means each sort sees only qualifying rows.
    auto left = witnessed_sort(witnessed_filter(std::move(students), options, juniors), options, by_id);
    auto right = witnessed_sort(witnessed_filter(std::move(enrollment), options, d_grades), options, by_id);
    return witnessed_join(std::move(left), std::move(right), by_id, by_id, MergeJoinMode::Inner, options);
}

}
