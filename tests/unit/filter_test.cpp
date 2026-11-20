#include "rqe/operator/filter.hpp"
#include "rqe/operator/scan.hpp"
#include "rqe/data/schema.hpp"
#include "rqe/execution/execution_context.hpp"
#include "rqe/expression/condition.hpp"
#include "common/test_helpers.hpp"

#include <limits>

#include <cstdint>
#include <memory>
#include <stdexcept>
#include <utility>
#include <variant>
#include <vector>

namespace {
using namespace rqe;
using rqe::test::require;
using rqe::test::require_throws;

Schema make_schema() {
    return Schema{{{"key", DataType::Int64, true}, {"id", DataType::Int64}}};
}

Row row(std::int64_t key, std::int64_t id) {
    return Row{{Value{key}, Value{id}}};
}

Row null_key_row(std::int64_t id) {
    return Row{{Value::null(DataType::Int64), Value{id}}};
}

std::unique_ptr<Plan> scan(std::vector<Row> rows) {
    return std::make_unique<ScanPlan>(make_schema(), std::move(rows));
}

std::vector<std::int64_t> drain_ids(Iterator& iterator) {
    std::vector<std::int64_t> ids;
    Row output;
    while (iterator.next(output)) {
        ids.push_back(std::get<std::int64_t>(output.value(1).storage()));
    }
    require(!iterator.next(output), "EOF was not repeatable");
    return ids;
}

void test_validation() {
    const auto schema = make_schema();
    require_throws<std::invalid_argument>([&] {
        FilterPlan plan{nullptr, column_equals(0, Value{1}, schema)};
    }, "null child accepted");
    require_throws<std::invalid_argument>([&] {
        FilterPlan plan{scan({}), RowPredicate{}};
    }, "empty predicate accepted");
    require_throws<std::invalid_argument>([&] {
        (void)column_equals(2, Value{1}, schema);
    }, "out-of-range column accepted");
    require_throws<std::invalid_argument>([&] {
        (void)column_equals(0, Value::null(DataType::Int64), schema);
    }, "NULL literal accepted");
    require_throws<std::invalid_argument>([&] {
        (void)column_equals(0, Value{"1"}, schema);
    }, "mismatched literal type accepted");
}

void test_filtering_and_sql_null_semantics() {
    ExecutionContext context{ExecutionOptions{65536, ".", 42, false}};
    FilterPlan plan{
        scan({row(1, 0), row(2, 1), null_key_row(2), row(1, 3), row(3, 4), row(1, 5)}),
        column_equals(0, Value{1}, make_schema())};
    require(plan.schema().column_count() == 2, "filter changed the child schema");
    auto iterator = plan.make_iterator(context);
    iterator->open();
    require(drain_ids(*iterator) == std::vector<std::int64_t>({0, 3, 5}),
            "filter kept wrong rows, reordered them, or matched a NULL key");
    iterator->close();
    require(context.memory().used_bytes() == 0, "filter leaked row memory");

    FilterPlan none{scan({row(2, 0), null_key_row(1)}), column_equals(0, Value{9}, make_schema())};
    iterator = none.make_iterator(context);
    iterator->open();
    require(drain_ids(*iterator).empty(), "no-match filter produced rows");
    iterator->close();

    FilterPlan empty{scan({}), column_equals(0, Value{1}, make_schema())};
    iterator = empty.make_iterator(context);
    iterator->open();
    require(drain_ids(*iterator).empty(), "empty input produced rows");
    iterator->close();
    require(context.memory().used_bytes() == 0, "filter leaked after close");
}

// Column equality agrees with conditions on the values that compare equal without being identical.
void test_equality_matches_conditions() {
    const Schema reals{{{"x", DataType::Double}}};
    const double nan = std::numeric_limits<double>::quiet_NaN();
    for (const auto& [literal, value] : std::vector<std::pair<double, double>>{{nan, -nan}, {0.0, -0.0}, {1.5, 2.5}}) {
        const Row row{{Value{value}}};
        const bool expected = Condition::compare(reals, 0, Comparison::Equal, Value{literal}).predicate()(row);
        require(column_equals(0, Value{literal}, reals)(row) == expected, "column equality disagreed with a condition");
    }
    require(column_equals(0, Value{nan}, reals)(Row{{Value{nan}}}), "NaN did not equal NaN as conditions and sorts have it");
}

void test_lifecycle_and_plan_lifetime() {
    ExecutionContext context{ExecutionOptions{65536, ".", 42, false}};
    auto iterator = [&] {
        FilterPlan plan{scan({row(1, 0), row(2, 1), row(1, 2)}),
                        column_equals(0, Value{1}, make_schema())};
        return plan.make_iterator(context);
    }();
    Row output{{Value{9}, Value{9}}};
    const auto sentinel = output;
    require_throws<std::logic_error>([&] { (void)iterator->next(output); },
                                     "next before open succeeded");
    iterator->open();
    require_throws<std::logic_error>([&] { iterator->open(); }, "double open succeeded");
    require(drain_ids(*iterator) == std::vector<std::int64_t>({0, 2}),
            "iterator lost predicate after plan destruction");
    rqe::test::check_row(output, sentinel);
    iterator->close();
    iterator->close();
    require_throws<std::logic_error>([&] { (void)iterator->next(output); },
                                     "next after close succeeded");
    iterator->open();
    require(drain_ids(*iterator) == std::vector<std::int64_t>({0, 2}),
            "reopen did not restart the filter");
    iterator->close();
}

void test_predicate_failure_propagates() {
    ExecutionContext context{ExecutionOptions{65536, ".", 42, false}};
    FilterPlan plan{scan({row(1, 0)}), [](const Row&) -> bool {
        throw std::runtime_error("predicate failure");
    }};
    auto iterator = plan.make_iterator(context);
    iterator->open();
    Row output;
    require_throws<std::runtime_error>([&] { (void)iterator->next(output); },
                                       "predicate failure was swallowed");
    iterator->close();
    output = Row{};
    require(context.memory().used_bytes() == 0, "failed predicate leaked memory");
}
}

int main() {
    return rqe::test::run_tests({
        {"validation", test_validation},
        {"filtering and SQL NULL semantics", test_filtering_and_sql_null_semantics},
        {"equality matches conditions", test_equality_matches_conditions},
        {"lifecycle and plan lifetime", test_lifecycle_and_plan_lifetime},
        {"predicate failure propagates", test_predicate_failure_propagates},
    });
}
