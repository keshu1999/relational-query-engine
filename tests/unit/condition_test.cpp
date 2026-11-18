#include "rqe/expression/condition.hpp"
#include "rqe/execution/execution_context.hpp"
#include "rqe/operator/filter.hpp"
#include "rqe/operator/scan.hpp"
#include "rqe/operator/witness.hpp"
#include "common/tamper_plan.hpp"
#include "common/test_helpers.hpp"

#include <array>
#include <limits>
#include <memory>
#include <stdexcept>
#include <utility>
#include <vector>

namespace {

using namespace rqe;
using rqe::test::require;
using rqe::test::require_throws;

Schema schema() {
    return Schema{{{"a", DataType::Int64, true}, {"b", DataType::Int64, true}, {"s", DataType::String, true},
                   {"d", DataType::Double, true}}};
}

Row row(std::optional<std::int64_t> a, std::optional<std::int64_t> b, const char* s, std::optional<double> d) {
    return Row{{a ? Value{*a} : Value::null(DataType::Int64), b ? Value{*b} : Value::null(DataType::Int64),
                s ? Value{s} : Value::null(DataType::String), d ? Value{*d} : Value::null(DataType::Double)}};
}

Condition a_is(Comparison op, std::int64_t literal) {
    return Condition::compare(schema(), 0, op, Value{literal});
}

void test_comparisons_against_literals() {
    const auto two = row(2, 5, "m", 1.5);
    require(a_is(Comparison::Equal, 2).evaluate(two) == Truth::True, "2 = 2 must be true");
    require(a_is(Comparison::NotEqual, 2).evaluate(two) == Truth::False, "2 <> 2 must be false");
    require(a_is(Comparison::Less, 3).evaluate(two) == Truth::True, "2 < 3 must be true");
    require(a_is(Comparison::LessEqual, 2).evaluate(two) == Truth::True, "2 <= 2 must be true");
    require(a_is(Comparison::Greater, 2).evaluate(two) == Truth::False, "2 > 2 must be false");
    require(a_is(Comparison::GreaterEqual, 3).evaluate(two) == Truth::False, "2 >= 3 must be false");
    const auto text = Condition::compare(schema(), 2, Comparison::Less, Value{"n"});
    require(text.evaluate(two) == Truth::True, "strings must compare lexicographically");
    const auto nan = row(1, 1, "x", std::numeric_limits<double>::quiet_NaN());
    require(Condition::compare(schema(), 3, Comparison::Greater, Value{1e300}).evaluate(nan) == Truth::True,
            "NaN must order after every number, as the sort does");
    const auto nulls = row(std::nullopt, std::nullopt, nullptr, std::nullopt);
    for (const auto op : {Comparison::Equal, Comparison::NotEqual, Comparison::Less, Comparison::LessEqual,
                          Comparison::Greater, Comparison::GreaterEqual}) {
        require(a_is(op, 1).evaluate(nulls) == Truth::Unknown, "a comparison with NULL must be unknown");
    }
}

void test_column_comparisons_and_null_tests() {
    const auto pair = Condition::compare_columns(schema(), 0, Comparison::Less, 1);
    require(pair.evaluate(row(1, 2, "x", 0.0)) == Truth::True, "1 < 2 must be true");
    require(pair.evaluate(row(3, 2, "x", 0.0)) == Truth::False, "3 < 2 must be false");
    require(pair.evaluate(row(1, std::nullopt, "x", 0.0)) == Truth::Unknown, "a NULL operand must give unknown");
    const auto missing = Condition::is_null(schema(), 1);
    require(missing.evaluate(row(1, std::nullopt, "x", 0.0)) == Truth::True, "IS NULL must be true for NULL");
    require(missing.evaluate(row(1, 2, "x", 0.0)) == Truth::False, "IS NULL must be false for a value");
    require((!missing).evaluate(row(1, std::nullopt, "x", 0.0)) == Truth::False, "IS NOT NULL is never unknown");
}

// Contains finds its text anywhere in a string, takes an empty text as always found, and is unknown for NULL.
void test_contains() {
    const auto holds_nn = Condition::contains(schema(), 2, "nn");
    require(holds_nn.evaluate(row(1, 1, "Anna", 0.0)) == Truth::True, "Anna must contain nn");
    require(holds_nn.evaluate(row(1, 1, "nn", 0.0)) == Truth::True, "a value equal to the text must contain it");
    require(holds_nn.evaluate(row(1, 1, "Ann", 0.0)) == Truth::True, "Ann must contain nn");
    require(holds_nn.evaluate(row(1, 1, "An", 0.0)) == Truth::False, "An must not contain nn");
    require(holds_nn.evaluate(row(1, 1, nullptr, 0.0)) == Truth::Unknown, "a NULL value must give unknown");
    require(Condition::contains(schema(), 2, "").evaluate(row(1, 1, "", 0.0)) == Truth::True,
            "an empty text must be found in an empty string");
    require(!holds_nn.predicate()(row(1, 1, nullptr, 0.0)), "a filter must drop a NULL value");
    require_throws<std::invalid_argument>([] { (void)Condition::contains(schema(), 0, "1"); },
                                          "contains on an integer column was accepted");
    require_throws<std::invalid_argument>([] { (void)Condition::contains(schema(), 9, "x"); },
                                          "contains on a missing column was accepted");
}

void test_three_valued_logic() {
    // On this row a = 1 is true, a = 2 is false, and b = 1 is unknown because b is NULL.
    const auto sample = row(1, std::nullopt, "x", 0.0);
    const std::array<Condition, 3> truths{a_is(Comparison::Equal, 1), a_is(Comparison::Equal, 2),
                                          Condition::compare(schema(), 1, Comparison::Equal, Value{std::int64_t{1}})};
    const std::array<Truth, 3> values{Truth::True, Truth::False, Truth::Unknown};
    const auto both = [](Truth x, Truth y) {
        if (x == Truth::False || y == Truth::False) return Truth::False;
        return x == Truth::True && y == Truth::True ? Truth::True : Truth::Unknown;
    };
    const auto either = [](Truth x, Truth y) {
        if (x == Truth::True || y == Truth::True) return Truth::True;
        return x == Truth::False && y == Truth::False ? Truth::False : Truth::Unknown;
    };
    for (std::size_t i = 0; i < 3; i++) {
        require(truths[i].evaluate(sample) == values[i], "the operand fixture is wrong");
        const Truth negated = values[i] == Truth::Unknown ? Truth::Unknown :
                              values[i] == Truth::True ? Truth::False : Truth::True;
        require((!truths[i]).evaluate(sample) == negated, "NOT must follow SQL's truth table");
        for (std::size_t j = 0; j < 3; j++) {
            require((truths[i] && truths[j]).evaluate(sample) == both(values[i], values[j]),
                    "AND must follow SQL's truth table");
            require((truths[i] || truths[j]).evaluate(sample) == either(values[i], values[j]),
                    "OR must follow SQL's truth table");
        }
    }
}

void test_predicate_passes_only_true() {
    const auto unknown = !Condition::compare(schema(), 1, Comparison::Equal, Value{std::int64_t{1}});
    const auto passes = unknown.predicate();
    require(!passes(row(1, std::nullopt, "x", 0.0)), "an unknown condition must not pass");
    require(passes(row(1, 2, "x", 0.0)), "a true condition must pass");
    require(!passes(row(1, 1, "x", 0.0)), "a false condition must not pass");
}

void test_validation() {
    require_throws<std::invalid_argument>([] { (void)Condition::compare(schema(), 9, Comparison::Equal, Value{1}); },
                                          "an out-of-range column was accepted");
    require_throws<std::invalid_argument>([] {
        (void)Condition::compare(schema(), 0, Comparison::Equal, Value::null(DataType::Int64));
    }, "a NULL literal was accepted");
    require_throws<std::invalid_argument>([] {
        (void)Condition::compare(schema(), 0, Comparison::Equal, Value{"1"});
    }, "a literal of the wrong type was accepted");
    require_throws<std::invalid_argument>([] {
        (void)Condition::compare_columns(schema(), 0, Comparison::Equal, 2);
    }, "columns of different types were compared");
    require_throws<std::invalid_argument>([] { (void)Condition::is_null(schema(), 4); },
                                          "an out-of-range IS NULL column was accepted");
    const auto condition = a_is(Comparison::Equal, 1);
    require_throws<std::invalid_argument>([&] { (void)condition.evaluate(Row{{Value{"x"}}}); },
                                          "a row of the wrong type was evaluated");
}

void test_witnessed_filter_with_a_condition() {
    // a > 1 AND NOT (s = 'skip') keeps rows whose a is above 1, unless s is 'skip' or unknown.
    const auto condition = a_is(Comparison::Greater, 1) && !Condition::compare(schema(), 2, Comparison::Equal,
                                                                               Value{"skip"});
    const std::vector<Row> rows{row(1, 0, "keep", 0.0), row(2, 0, "keep", 0.0), row(3, 0, "skip", 0.0),
                                row(4, 0, nullptr, 0.0), row(std::nullopt, 0, "keep", 0.0), row(5, 0, "keep", 0.0)};
    const auto plan = [&](bool tamper) {
        auto state = std::make_shared<WitnessState>();
        auto input = std::make_unique<WitnessPlan>(std::make_unique<ScanPlan>(schema(), rows), state,
                                                   WitnessRole::Input);
        std::unique_ptr<Plan> filter = std::make_unique<FilterPlan>(std::move(input), condition.predicate());
        if (tamper) {
            filter = std::make_unique<rqe::test::TamperPlan>(std::move(filter), rqe::test::TamperPlan::Action::Drop, 0);
        }
        return std::make_unique<WitnessPlan>(std::move(filter), state, WitnessCheck::filter(condition.predicate()));
    };
    ExecutionContext context{ExecutionOptions{1 << 20, ".", 42, false}};
    require(rqe::test::drain(*plan(false), context) == 2, "the filter must keep exactly rows 2 and 5");
    rqe::test::require_detected(*plan(true), context, "qualifying input rows");
    require(context.memory().used_bytes() == 0, "the filter leaked memory");
}

}

int main() {
    return rqe::test::run_tests({
        {"comparisons against literals", test_comparisons_against_literals},
        {"column comparisons and NULL tests", test_column_comparisons_and_null_tests},
        {"contains", test_contains},
        {"three-valued logic", test_three_valued_logic},
        {"predicate passes only true", test_predicate_passes_only_true},
        {"validation", test_validation},
        {"witnessed filter with a condition", test_witnessed_filter_with_a_condition},
    });
}
