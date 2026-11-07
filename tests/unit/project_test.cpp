#include "rqe/operator/project.hpp"
#include "rqe/execution/execution_context.hpp"
#include "rqe/operator/scan.hpp"
#include "rqe/operator/witness.hpp"
#include "common/tamper_plan.hpp"
#include "common/test_helpers.hpp"

#include <memory>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace {

using namespace rqe;
using rqe::test::require;
using rqe::test::require_throws;
using Action = rqe::test::TamperPlan::Action;

Schema schema() {
    return Schema{{{"a", DataType::Int64}, {"s", DataType::String}, {"b", DataType::Int64, true}}};
}

std::vector<Row> rows() {
    return {Row{{Value{1}, Value{"one"}, Value{10}}}, Row{{Value{2}, Value{"two"}, Value::null(DataType::Int64)}},
            Row{{Value{3}, Value{"three"}, Value{30}}}};
}

std::unique_ptr<Plan> scan() {
    return std::make_unique<ScanPlan>(schema(), rows());
}

std::string_view text(const Value& value) {
    const auto& stored = std::get<ValueString>(value.storage());
    return {stored.data(), stored.size()};
}

void test_reorders_and_repeats_columns() {
    const ProjectPlan plan{scan(), {2, 1, 0, 1}};
    require(plan.schema().column_count() == 4 && plan.schema().column(0).name == "b" &&
            plan.schema().column(0).nullable && plan.schema().column(3).name == "s", "projected schema is wrong");
    ExecutionContext context{ExecutionOptions{1 << 20, ".", 42, false}};
    auto iterator = plan.make_iterator(context);
    iterator->open();
    Row output;
    require(iterator->next(output), "projection ended early");
    require(std::get<std::int64_t>(output.value(0).storage()) == 10 && text(output.value(1)) == "one" &&
            std::get<std::int64_t>(output.value(2).storage()) == 1 && text(output.value(3)) == "one",
            "projected values are wrong");
    require(iterator->next(output) && output.value(0).is_null(), "a NULL value was not carried through");
    require(iterator->next(output) && !iterator->next(output), "projection emitted the wrong number of rows");
    iterator->close();
    iterator->open();
    require(iterator->next(output) && text(output.value(1)) == "one", "reopening did not restart the projection");
    iterator->close();
    output = Row{};
    require(context.memory().used_bytes() == 0, "projection leaked memory");
}

void test_validation_and_lifecycle() {
    require_throws<std::invalid_argument>([] { ProjectPlan plan{scan(), {}}; }, "an empty projection was accepted");
    require_throws<std::invalid_argument>([] { ProjectPlan plan{scan(), {3}}; }, "an out-of-range column was accepted");
    require_throws<std::invalid_argument>([] { ProjectPlan plan{nullptr, {0}}; }, "a null child was accepted");
    ExecutionContext context{ExecutionOptions{1 << 20, ".", 42, false}};
    const ProjectPlan plan{scan(), {0}};
    auto iterator = plan.make_iterator(context);
    Row output;
    require_throws<std::logic_error>([&] { (void)iterator->next(output); }, "next before open succeeded");
    iterator->open();
    require_throws<std::logic_error>([&] { iterator->open(); }, "a double open succeeded");
    iterator->close();
}

std::unique_ptr<Plan> witnessed(const std::vector<std::size_t>& columns, std::optional<Action> tamper = std::nullopt,
                                std::optional<Value> value = std::nullopt) {
    auto state = std::make_shared<WitnessState>();
    auto input = std::make_unique<WitnessPlan>(scan(), state, WitnessRole::Input);
    std::unique_ptr<Plan> project = std::make_unique<ProjectPlan>(std::move(input), columns);
    if (tamper) {
        project = std::make_unique<rqe::test::TamperPlan>(std::move(project), *tamper, 1, 0, std::move(value));
    }
    return std::make_unique<WitnessPlan>(std::move(project), state, WitnessCheck::projection(columns));
}

void test_witness_checks_projected_rows() {
    ExecutionContext context{ExecutionOptions{1 << 20, ".", 42, false}};
    require(rqe::test::drain(*witnessed({1, 0}), context) == 3, "a correct projection failed its witness");
    for (const auto action : {Action::Drop, Action::Duplicate}) {
        rqe::test::require_detected(*witnessed({1, 0}, action), context, "chosen columns");
    }
    rqe::test::require_detected(*witnessed({1, 0}, Action::Replace, Value{"forged"}), context, "chosen columns");
    require_throws<std::invalid_argument>([] {
        auto state = std::make_shared<WitnessState>();
        WitnessPlan plan{std::make_unique<ProjectPlan>(scan(), std::vector<std::size_t>{0}), state,
                         WitnessCheck::projection({0, 1})};
    }, "a projection witness with the wrong column count was accepted");
    require(context.memory().used_bytes() == 0, "the projection witness leaked memory");
}

}

int main() {
    return rqe::test::run_tests({
        {"reorders and repeats columns", test_reorders_and_repeats_columns},
        {"validation and lifecycle", test_validation_and_lifecycle},
        {"witness checks projected rows", test_witness_checks_projected_rows},
    });
}
