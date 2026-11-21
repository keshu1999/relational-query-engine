#include "rqe/operator/limit.hpp"
#include "rqe/operator/scan.hpp"
#include "rqe/execution/execution_context.hpp"
#include "common/execution_helpers.hpp"
#include "common/test_helpers.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <vector>

namespace {

using namespace rqe;
using rqe::test::require;
using rqe::test::require_throws;

Schema numbers_schema(bool nullable = false) {
    return Schema{{{"n", DataType::Int64, nullable}}};
}

std::unique_ptr<Plan> numbers(std::int64_t from, std::int64_t to, bool nullable = false) {
    std::vector<Row> rows;
    for (std::int64_t i = from; i < to; i++) {
        rows.push_back(Row{{Value{i}}});
    }
    return std::make_unique<ScanPlan>(numbers_schema(nullable), std::move(rows));
}

std::vector<std::int64_t> values_of(const Plan& plan) {
    ExecutionContext context{ExecutionOptions{1 << 20, ".", 42, false}};
    std::vector<std::int64_t> values;
    for (const auto& row : rqe::test::execute(plan, context)) {
        values.push_back(std::get<std::int64_t>(row.value(0).storage()));
    }
    require(context.memory().used_bytes() == 0, "the operator leaked memory");
    return values;
}

void test_limit_and_offset() {
    require(values_of(LimitPlan{numbers(0, 10), 3}) == std::vector<std::int64_t>{0, 1, 2}, "LIMIT 3 is wrong");
    require(values_of(LimitPlan{numbers(0, 10), 3, 8}) == std::vector<std::int64_t>{8, 9}, "an offset near the end is wrong");
    require(values_of(LimitPlan{numbers(0, 10), std::nullopt, 7}) == std::vector<std::int64_t>{7, 8, 9},
            "an offset without a limit is wrong");
    require(values_of(LimitPlan{numbers(0, 10), 0}).empty(), "LIMIT 0 produced rows");
    require(values_of(LimitPlan{numbers(0, 10), 5, 20}).empty(), "an offset past the end produced rows");
    require_throws<std::invalid_argument>([] { LimitPlan plan{nullptr, 1}; }, "a null child was accepted");
}

void test_limit_reopens() {
    const LimitPlan plan{numbers(0, 10), 2, 1};
    ExecutionContext context{ExecutionOptions{1 << 20, ".", 42, false}};
    auto iterator = plan.make_iterator(context);
    for (int pass = 0; pass < 2; pass++) {
        iterator->open();
        Row row;
        require(iterator->next(row) && std::get<std::int64_t>(row.value(0).storage()) == 1, "the first row is wrong");
        require(iterator->next(row) && !iterator->next(row) && !iterator->next(row), "the limit did not stop the rows");
        iterator->close();
    }
    Row row;
    require_throws<std::logic_error>([&] { (void)iterator->next(row); }, "next after close succeeded");
}

void test_concat() {
    std::vector<std::unique_ptr<Plan>> children;
    children.push_back(numbers(0, 2));
    children.push_back(numbers(5, 5));
    children.push_back(numbers(7, 9, true));
    const ConcatPlan plan{std::move(children)};
    require(plan.schema().column(0).nullable, "a nullable child did not make the output nullable");
    require(values_of(plan) == std::vector<std::int64_t>{0, 1, 7, 8}, "concatenation lost or reordered rows");
    require(values_of(plan) == std::vector<std::int64_t>{0, 1, 7, 8}, "a second run differed");
}

void test_concat_validation() {
    require_throws<std::invalid_argument>([] { ConcatPlan plan{std::vector<std::unique_ptr<Plan>>{}}; },
                                          "no children were accepted");
    require_throws<std::invalid_argument>([] {
        std::vector<std::unique_ptr<Plan>> children;
        children.push_back(numbers(0, 1));
        children.push_back(std::make_unique<ScanPlan>(Schema{{{"s", DataType::String}}}, std::vector<Row>{}));
        ConcatPlan plan{std::move(children)};
    }, "children of different types were accepted");
    require_throws<std::invalid_argument>([] {
        std::vector<std::unique_ptr<Plan>> children;
        children.push_back(numbers(0, 1));
        children.push_back(std::make_unique<ScanPlan>(
            Schema{{{"a", DataType::Int64}, {"b", DataType::Int64}}}, std::vector<Row>{}));
        ConcatPlan plan{std::move(children)};
    }, "children of different widths were accepted");
}

}

int main() {
    return rqe::test::run_tests({
        {"limit and offset", test_limit_and_offset},
        {"limit reopens", test_limit_reopens},
        {"concat", test_concat},
        {"concat validation", test_concat_validation},
    });
}
