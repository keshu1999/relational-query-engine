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
    // Ann and Cy have two enrollments each, the two students with id 2 each pair with both id-2 enrollments, and Di has one.
    const auto expected = rqe::test::join_students(students_fixture(), enrollment_fixture(), false);
    require(expected.size() == 9, "oracle disagrees with the documented fixture result");
    for (const bool witnessed : {true, false}) {
        ExecutionContext context{ExecutionOptions{1024 * 1024, ".", 42, false}};
        const auto plan = make_query_1(scan(students_schema(), students_fixture()),
                                       scan(enrollment_schema(), enrollment_fixture()), {Placement::InStream, witnessed});
        require(plan->schema().column_count() == 6, "query 1 output must hold both relations' columns");
        require(rqe::test::run_query(*plan, context, 0) == expected, "query 1 result differs from the oracle");
        require(context.memory().used_bytes() == 0, "query 1 leaked memory");
    }
}

void test_empty_inputs() {
    ExecutionContext context{ExecutionOptions{1024 * 1024, ".", 42, false}};
    const auto no_enrollment = make_query_1(scan(students_schema(), students_fixture()),
                                            scan(enrollment_schema(), {}), {});
    require(rqe::test::run_query(*no_enrollment, context, 0).empty(), "join with empty enrollment produced rows");
    const auto no_students = make_query_1(scan(students_schema(), {}), scan(enrollment_schema(), enrollment_fixture()), {});
    require(rqe::test::run_query(*no_students, context, 0).empty(), "join with no students produced rows");
}

void test_large_input_spills_within_budget() {
    // 3,000 students and 9,000 enrollments against a 64 KiB budget, so both sorts spill before the join.
    rqe::test::TemporaryDirectory directory;
    ExecutionContext context{ExecutionOptions{65536, directory.path(), 42, false}};
    const auto plan = make_query_1(generated_students(3000), generated_enrollment(9000, 3000, 200), {});
    const auto expected = rqe::test::join_students(rqe::test::read_relation(*generated_students(3000)),
                                                   rqe::test::read_relation(*generated_enrollment(9000, 3000, 200)), false);
    require(rqe::test::run_query(*plan, context, 0) == expected, "large query 1 differs from the oracle");
    require(context.stats().sort_metrics.size() == 2 && context.stats().sort_metrics[0].initial_runs.size() >= 2,
            "query 1 sorts did not spill under a small budget");
    require(context.memory().peak_bytes() <= 65536, "query 1 exceeded its memory budget");
    require(context.memory().used_bytes() == 0, "query 1 leaked memory");
    require(std::filesystem::is_empty(directory.path()), "query 1 left run files behind");
}

}

int main() {
    return rqe::test::run_tests({
        {"fixture", test_fixture},
        {"empty inputs", test_empty_inputs},
        {"large input spills within budget", test_large_input_spills_within_budget},
    });
}
