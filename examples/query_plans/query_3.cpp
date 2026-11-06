#include "query_plans.hpp"
#include "witnessing.hpp"

#include <stdexcept>
#include <utility>

namespace rqe::queries {

std::unique_ptr<Plan> make_query_3(std::unique_ptr<Plan> students, std::unique_ptr<Plan> enrollment,
                                   const QueryOptions& options) {
    if (!students || !enrollment) {
        throw std::invalid_argument("Query 3 requires the students and enrollment relations");
    }
    const SortKey by_id{KeyColumn{0}};
    return witnessed_join(witnessed_sort(std::move(students), options, by_id),
                          witnessed_sort(std::move(enrollment), options, by_id), by_id, by_id,
                          MergeJoinMode::LeftOuter, options);
}

}
