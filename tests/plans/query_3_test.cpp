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

void test_fixture() {
    // Query 1's nine pairs plus Ed, who has no enrollments and is padded with NULLs.
    const auto expected = rqe::test::join_students(students_fixture(), enrollment_fixture(), true);
    require(expected.size() == 10, "oracle disagrees with the documented fixture result");
    for (const bool witnessed : {true, false}) {
        ExecutionContext context{ExecutionOptions{1024 * 1024, ".", 42, false}};
        const auto plan = make_query_3(scan(students_schema(), students_fixture()),
                                       scan(enrollment_schema(), enrollment_fixture()), {Placement::InStream, witnessed});
        require(plan->schema().column(3).nullable && plan->schema().column(4).nullable,
                "left join must make the enrollment columns nullable");
        require(rqe::test::run_query(*plan, context, 0) == expected, "query 3 result differs from the oracle");
        require(context.memory().used_bytes() == 0, "query 3 leaked memory");
    }
}

void test_empty_enrollment_keeps_every_student() {
    ExecutionContext context{ExecutionOptions{1024 * 1024, ".", 42, false}};
    const auto plan = make_query_3(scan(students_schema(), students_fixture()), scan(enrollment_schema(), {}), {});
    require(rqe::test::run_query(*plan, context, 0) == rqe::test::join_students(students_fixture(), {}, true),
            "left join with empty enrollment lost students");
}

void test_large_input_spills_within_budget() {
    rqe::test::TemporaryDirectory directory;
    ExecutionContext context{ExecutionOptions{65536, directory.path(), 42, false}};
    const auto plan = make_query_3(generated_students(3000), generated_enrollment(4000, 3000, 200), {});
    const auto expected = rqe::test::join_students(rqe::test::read_relation(*generated_students(3000)),
                                                   rqe::test::read_relation(*generated_enrollment(4000, 3000, 200)), true);
    require(rqe::test::run_query(*plan, context, 0) == expected, "large query 3 differs from the oracle");
    require(context.stats().bytes_written > 0, "query 3 did not spill under a small budget");
    require(context.memory().peak_bytes() <= 65536, "query 3 exceeded its memory budget");
    require(context.memory().used_bytes() == 0, "query 3 leaked memory");
    require(std::filesystem::is_empty(directory.path()), "query 3 left run files behind");
}

}

int main() {
    return rqe::test::run_tests({
        {"fixture", test_fixture},
        {"empty enrollment keeps every student", test_empty_enrollment_keeps_every_student},
        {"large input spills within budget", test_large_input_spills_within_budget},
    });
}
