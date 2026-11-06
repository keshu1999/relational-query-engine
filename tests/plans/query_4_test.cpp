#include "query_plans.hpp"
#include "university_oracle.hpp"

#include "rqe/operator/scan.hpp"
#include "common/file_helpers.hpp"
#include "common/test_helpers.hpp"

#include <algorithm>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace {

using namespace rqe;
using namespace rqe::queries;
using rqe::test::require;

std::unique_ptr<Plan> scan(Schema schema, std::vector<Row> rows) {
    return std::make_unique<ScanPlan>(std::move(schema), std::move(rows));
}

// Triple nested loops on s.id = e.id and c.no = e.no.
std::vector<std::string> oracle(const std::vector<Row>& students, const std::vector<Row>& enrollment,
                                const std::vector<Row>& courses) {
    std::vector<std::string> rows;
    for (const auto& student : students) {
        for (const auto& taken : enrollment) {
            const auto id = rqe::test::integer_at(taken, 0);
            if (!id || *id != *rqe::test::integer_at(student, 0)) {
                continue;
            }
            for (const auto& course : courses) {
                if (rqe::test::integer_at(course, 0) == rqe::test::integer_at(taken, 1)) {
                    rows.push_back(rqe::test::describe(student) + rqe::test::describe(taken) +
                                   rqe::test::describe(course));
                }
            }
        }
    }
    std::sort(rows.begin(), rows.end());
    return rows;
}

void test_fixture() {
    // Query 1's nine pairs minus Di's enrollment in course 999, which no course matches.
    const auto expected = oracle(students_fixture(), enrollment_fixture(), courses_fixture());
    require(expected.size() == 8, "oracle disagrees with the documented fixture result");
    for (const bool witnessed : {true, false}) {
        ExecutionContext context{ExecutionOptions{1024 * 1024, ".", 42, false}};
        const auto plan = make_query_4(scan(students_schema(), students_fixture()),
                                       scan(enrollment_schema(), enrollment_fixture()),
                                       scan(courses_schema(), courses_fixture()), {Placement::InStream, witnessed});
        require(plan->schema().column_count() == 8, "query 4 output must hold all three relations' columns");
        require(rqe::test::run_query(*plan, context, 4) == expected, "query 4 result differs from the oracle");
        require(context.memory().used_bytes() == 0, "query 4 leaked memory");
    }
}

void test_no_courses() {
    ExecutionContext context{ExecutionOptions{1024 * 1024, ".", 42, false}};
    const auto plan = make_query_4(scan(students_schema(), students_fixture()),
                                   scan(enrollment_schema(), enrollment_fixture()), scan(courses_schema(), {}), {});
    require(rqe::test::run_query(*plan, context, 4).empty(), "query 4 without courses produced rows");
}

void test_large_input_spills_within_budget() {
    rqe::test::TemporaryDirectory directory;
    ExecutionContext context{ExecutionOptions{65536, directory.path(), 42, false}};
    const auto plan = make_query_4(generated_students(2000), generated_enrollment(6000, 2000, 150),
                                   generated_courses(150), {});
    const auto expected = oracle(rqe::test::read_relation(*generated_students(2000)),
                                 rqe::test::read_relation(*generated_enrollment(6000, 2000, 150)),
                                 rqe::test::read_relation(*generated_courses(150)));
    require(rqe::test::run_query(*plan, context, 4) == expected, "large query 4 differs from the oracle");
    require(context.stats().sort_metrics.size() == 4, "query 4 must run four sorts, including the re-sort on e.no");
    require(context.stats().bytes_written > 0, "query 4 did not spill under a small budget");
    require(context.memory().peak_bytes() <= 65536, "query 4 exceeded its memory budget");
    require(context.memory().used_bytes() == 0, "query 4 leaked memory");
    require(std::filesystem::is_empty(directory.path()), "query 4 left run files behind");
}

}

int main() {
    return rqe::test::run_tests({
        {"fixture", test_fixture},
        {"no courses", test_no_courses},
        {"large input spills within budget", test_large_input_spills_within_budget},
    });
}
