#include "query_plans.hpp"
#include "witnessing.hpp"

#include <stdexcept>
#include <utility>

namespace rqe::queries {

std::unique_ptr<Plan> make_query_4(std::unique_ptr<Plan> students, std::unique_ptr<Plan> enrollment,
                                   std::unique_ptr<Plan> courses, const QueryOptions& options) {
    if (!students || !enrollment || !courses) {
        throw std::invalid_argument("Query 4 requires the students, enrollment and courses relations");
    }
    const SortKey by_id{KeyColumn{0}};
    auto student_enrollment = witnessed_join(witnessed_sort(std::move(students), options, by_id),
                                             witnessed_sort(std::move(enrollment), options, by_id), by_id, by_id,
                                             MergeJoinMode::Inner, options);
    // The joined rows hold the three student columns first, so e.no is column 4.
    const SortKey by_enrollment_no{KeyColumn{4}};
    const SortKey by_course_no{KeyColumn{0}};
    return witnessed_join(witnessed_sort(std::move(student_enrollment), options, by_enrollment_no),
                          witnessed_sort(std::move(courses), options, by_course_no), by_enrollment_no, by_course_no,
                          MergeJoinMode::Inner, options);
}

}
