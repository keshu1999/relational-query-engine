#include "query_plans.hpp"
#include "grouping_oracle.hpp"

#include "rqe/operator/scan.hpp"
#include "common/file_helpers.hpp"
#include "common/test_helpers.hpp"

#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <set>
#include <vector>

namespace {
using namespace rqe;
using namespace rqe::queries;
using rqe::test::GroupKey;
using rqe::test::require;
using rqe::test::require_result;

std::unique_ptr<Plan> fixture() {
    return std::make_unique<ScanPlan>(grouping_relation_schema(), grouping_relation_fixture());
}

std::vector<Row> oracle(const Plan& relation) {
    std::map<GroupKey, std::set<std::int64_t>> values;
    for (const auto& row : rqe::test::read_relation(relation)) {
        auto& group = values[row.b];
        if (row.a) {
            group.insert(*row.a);
        }
    }
    std::map<GroupKey, std::int64_t> counts;
    for (const auto& [key, group] : values) {
        counts[key] = static_cast<std::int64_t>(group.size());
    }
    return rqe::test::expected_rows(counts);
}

void test_fixture_in_both_placements() {
    // w repeats one A value, x has two distinct values plus a NULL, y has only NULL A values, and NULL B has one distinct value.
    const std::vector<Row> expected{
        Row{{Value{"w"}, Value{std::int64_t{1}}}}, Row{{Value{"x"}, Value{std::int64_t{2}}}},
        Row{{Value{"y"}, Value{std::int64_t{0}}}}, Row{{Value{"z"}, Value{std::int64_t{1}}}},
        Row{{Value::null(DataType::String), Value{std::int64_t{1}}}},
    };
    rqe::test::check_rows(oracle(*fixture()), expected);
    for (const auto placement : {Placement::InSort, Placement::InStream}) {
        for (const bool witnessed : {true, false}) {
            ExecutionContext context{ExecutionOptions{1024 * 1024, ".", 42, false}};
            const auto plan = make_query_6(fixture(), {placement, witnessed});
            require(plan->schema().column_count() == 2 && plan->schema().column(1).name == "count_distinct_a",
                    "query 6 output schema is incorrect");
            require_result(*plan, context, expected);
            require(context.memory().used_bytes() == 0, "query 6 leaked memory");
        }
    }
}

void test_empty_input_has_no_groups() {
    for (const auto placement : {Placement::InSort, Placement::InStream}) {
        ExecutionContext context{ExecutionOptions{1024 * 1024, ".", 42, false}};
        const auto plan = make_query_6(std::make_unique<ScanPlan>(grouping_relation_schema(), std::vector<Row>{}),
                                       {placement, true});
        require_result(*plan, context, {});
    }
}

void test_large_input_spills_within_budget() {
    // 20,000 generated rows in 2,000 groups against a 64 KiB budget, so both placements spill sorted runs.
    for (const auto placement : {Placement::InSort, Placement::InStream}) {
        rqe::test::TemporaryDirectory directory;
        ExecutionContext context{ExecutionOptions{65536, directory.path(), 42, false}};
        const auto plan = make_query_6(generated_grouping_relation(20000, 2000), {placement, true, 4096});
        require_result(*plan, context, oracle(*generated_grouping_relation(20000, 2000)));
        const auto& metrics = context.stats().sort_metrics.back();
        require(metrics.initial_runs.size() >= 2, "query 6 did not spill under a small budget");
        require(context.memory().peak_bytes() <= 65536, "query 6 exceeded its memory budget");
        require(context.memory().used_bytes() == 0, "query 6 leaked memory");
        require(std::filesystem::is_empty(directory.path()), "query 6 left run files behind");
    }
}
}

int main() {
    return rqe::test::run_tests({
        {"fixture in both placements", test_fixture_in_both_placements},
        {"empty input has no groups", test_empty_input_has_no_groups},
        {"large input spills within budget", test_large_input_spills_within_budget},
    });
}
