#include "query_plans.hpp"
#include "university_oracle.hpp"

#include "rqe/operator/scan.hpp"
#include "common/file_helpers.hpp"
#include "common/test_helpers.hpp"

#include <filesystem>
#include <memory>
#include <vector>

namespace {

using namespace rqe;
using namespace rqe::queries;
using rqe::test::require;

std::unique_ptr<Plan> scan(Schema schema, std::vector<Row> rows) {
    return std::make_unique<ScanPlan>(std::move(schema), std::move(rows));
}

// The oracle filters with plain string comparison, so a NULL year or grade never qualifies.
std::vector<std::string> oracle(const std::vector<Row>& students, const std::vector<Row>& enrollment) {
    std::vector<Row> juniors;
    std::vector<Row> d_grades;
    for (const auto& student : students) {
        if (rqe::test::string_at(student, 2) == std::optional<std::string>{"junior"}) {
            juniors.push_back(student.clone(*std::make_unique<MemoryBudget>(1 << 20)));
        }
    }
    for (const auto& course : enrollment) {
        if (rqe::test::string_at(course, 2) == std::optional<std::string>{"D"}) {
            d_grades.push_back(course.clone(*std::make_unique<MemoryBudget>(1 << 20)));
        }
    }
    return rqe::test::join_students(juniors, d_grades, false);
}

void test_fixture() {
    // Juniors Ann, Bea and Cy each have one D.
    // Di's NULL year, Bob's senior year and the NULL-id D never qualify.
    const auto expected = oracle(students_fixture(), enrollment_fixture());
    require(expected.size() == 3, "oracle disagrees with the documented fixture result");
    for (const bool witnessed : {true, false}) {
        ExecutionContext context{ExecutionOptions{1024 * 1024, ".", 42, false}};
        const auto plan = make_query_2(scan(students_schema(), students_fixture()),
                                       scan(enrollment_schema(), enrollment_fixture()), {Placement::InStream, witnessed});
        require(rqe::test::run_query(*plan, context, 0) == expected, "query 2 result differs from the oracle");
        require(context.memory().used_bytes() == 0, "query 2 leaked memory");
    }
}

void test_no_qualifying_rows() {
    ExecutionContext context{ExecutionOptions{1024 * 1024, ".", 42, false}};
    std::vector<Row> seniors{Row{{Value{1}, Value{"Ann"}, Value{"senior"}}}};
    const auto plan = make_query_2(scan(students_schema(), std::move(seniors)),
                                   scan(enrollment_schema(), enrollment_fixture()), {});
    require(rqe::test::run_query(*plan, context, 0).empty(), "query 2 kept a non-junior student");
}

void test_large_input_spills_within_budget() {
    rqe::test::TemporaryDirectory directory;
    ExecutionContext context{ExecutionOptions{32768, directory.path(), 42, false}};
    const auto plan = make_query_2(generated_students(4000), generated_enrollment(12000, 4000, 200), {});
    const auto expected = oracle(rqe::test::read_relation(*generated_students(4000)),
                                 rqe::test::read_relation(*generated_enrollment(12000, 4000, 200)));
    require(!expected.empty(), "generated input has no qualifying pairs");
    require(rqe::test::run_query(*plan, context, 0) == expected, "large query 2 differs from the oracle");
    require(context.stats().bytes_written > 0, "query 2 did not spill under a small budget");
    require(context.memory().peak_bytes() <= 32768, "query 2 exceeded its memory budget");
    require(context.memory().used_bytes() == 0, "query 2 leaked memory");
    require(std::filesystem::is_empty(directory.path()), "query 2 left run files behind");
}

}

int main() {
    return rqe::test::run_tests({
        {"fixture", test_fixture},
        {"no qualifying rows", test_no_qualifying_rows},
        {"large input spills within budget", test_large_input_spills_within_budget},
    });
}
