#include "rqe/expression/parse.hpp"
#include "common/test_helpers.hpp"

#include <cstddef>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using namespace rqe;
using rqe::test::repeat;
using rqe::test::require;

const Schema& schema() {
    static const Schema columns = parse_schema("id:int64, name:string?, score:double?, ok:bool?, rank:int");
    return columns;
}

Row row(std::int64_t id, const char* name, std::optional<double> score, std::optional<bool> ok, std::int64_t rank) {
    return Row{{Value{id}, name ? Value{name} : Value::null(DataType::String),
                score ? Value{*score} : Value::null(DataType::Double),
                ok ? Value{*ok} : Value::null(DataType::Boolean), Value{rank}}};
}

Truth eval(const char* condition, const Row& row) {
    return parse_condition(condition, schema()).evaluate(row);
}

template <typename Parse>
void require_rejected(Parse&& parse, const char* reason) {
    try {
        parse();
    } catch (const std::invalid_argument& error) {
        require(std::string{error.what()}.find(reason) != std::string::npos,
                (std::string{"text was rejected for the wrong reason: "} + error.what()).c_str());
        return;
    }
    throw std::runtime_error(std::string{"invalid text was accepted: "} + reason);
}

void test_schemas() {
    const auto& columns = schema();
    require(columns.column_count() == 5, "the schema has the wrong column count");
    require(columns.column(0).type == DataType::Int64 && !columns.column(0).nullable, "id must be a non-null int64");
    require(columns.column(1).type == DataType::String && columns.column(1).nullable, "name must be a nullable string");
    require(columns.column(3).type == DataType::Boolean && columns.column(4).type == DataType::Int64,
            "type aliases were not recognized");
    require_rejected([] { (void)parse_schema("id"); }, "needs name:type");
    require_rejected([] { (void)parse_schema("id:decimal"); }, "unknown type 'decimal'");
    require_rejected([] { (void)parse_schema("id:int, id:string"); }, "duplicate column name 'id'");
    require_rejected([] { (void)parse_schema("1st:int"); }, "invalid column name '1st'");
    require_rejected([] { (void)parse_schema("a:int,,b:int"); }, "empty item");
}

void test_conditions() {
    const auto ann = row(1, "y", 2.0, true, 5);
    require(eval("id = 1", ann) == Truth::True, "a simple comparison failed");
    require(eval("id = 1 or id = 2 and name = 'x'", ann) == Truth::True, "AND must bind tighter than OR");
    require(eval("(id = 1 or id = 2) and name = 'x'", ann) == Truth::False, "parentheses were ignored");
    require(eval("NOT id > 2 AnD ok = TRUE", ann) == Truth::True, "keywords must ignore case");
    require(eval("3 > id", ann) == Truth::True, "a literal on the left must flip the comparison");
    require(eval("score >= 2 and score < 2.5 and id > -5", ann) == Truth::True, "numeric literals were misread");
    require(eval("id < rank", ann) == Truth::True, "a column comparison failed");
    require(eval("name = 'O''Brien'", row(1, "O'Brien", 0.0, true, 0)) == Truth::True, "a doubled quote was misread");
    const auto unknown = row(1, nullptr, std::nullopt, std::nullopt, 0);
    require(eval("name = 'x'", unknown) == Truth::Unknown, "a comparison with NULL must be unknown");
    require(eval("name is null and score is not null", unknown) == Truth::False, "IS [NOT] NULL was misread");
    require(eval("not (name = 'x') or id = 1", unknown) == Truth::True, "OR must be true when one side is true");
}

void test_condition_errors() {
    const auto reject = [](const char* condition, const char* reason) {
        require_rejected([&] { (void)parse_condition(condition, schema()); }, reason);
    };
    reject("id = 'x'", "not a valid literal for column id");
    reject("id = 1.5", "not a valid literal for column id");
    reject("id = null", "use IS NULL");
    reject("nope = 1", "unknown column 'nope'");
    reject("id = 1 and", "incomplete condition");
    reject("id = 1)", "unexpected ')'");
    reject("'a' = 'b'", "needs at least one column");
    reject("name = 'x", "unterminated string");
    reject("id ~ 3", "unexpected character '~'");
    reject("(id = 1", "missing ')'");
    reject("id < score", "different types");
}

// Each AND, OR, NOT and pair of parentheses adds a level, and deeper input stops the parser on its way in.
void test_condition_depth() {
    const auto ann = row(1, "y", 2.0, true, 5);
    const auto reject = [](const std::string& condition, const char* reason) {
        require_rejected([&] { (void)parse_condition(condition, schema()); }, reason);
    };
    const char* limit = "the condition is nested more than 500 levels deep";
    const auto parens = [](std::size_t n) { return repeat("(", n) + "id = 1" + repeat(")", n); };
    const auto nots = [](std::size_t n) { return repeat("not ", n) + "id = 1"; };
    const auto ors = [](std::size_t n) { return "id = 0" + repeat(" or id = 1", n); };
    const auto ands = [](std::size_t n) { return "id = 1" + repeat(" and id = 1", n); };
    const auto mixed = [](std::size_t n) {
        std::string condition = "id = 1";
        for (std::size_t i = 0; i < n; i++) {
            condition = i % 2 == 0 ? "not (" + condition + ")" : "id = 0 or (" + condition + ")";
        }
        return condition;
    };
    const auto within = [&](const std::string& condition, Truth expected, const char* message) {
        try {
            require(eval(condition.c_str(), ann) == expected, message);
        } catch (const std::invalid_argument& error) {
            throw std::runtime_error(std::string{message} + ": " + error.what());
        }
    };
    within(parens(499), Truth::True, "parentheses at the depth limit were misread");
    within(nots(499), Truth::False, "NOTs at the depth limit were misread");
    within(ors(499), Truth::True, "ORs at the depth limit were misread");
    within(ands(499), Truth::True, "ANDs at the depth limit were misread");
    within(mixed(249), Truth::False, "NOTs and ORs at the depth limit were misread");
    within("((id = 1))" + repeat(" or ((id = 1))", 299), Truth::True, "parentheses side by side were counted as nested");
    for (const auto& condition : {parens(500), nots(500), ors(500), ands(500), mixed(250)}) {
        reject(condition, limit);
    }
    reject(repeat("(", 500) + "id = 1", limit);
    reject(repeat("not ", 500) + "id = 'x'", limit);
    for (const auto& condition : {parens(100000), nots(100000), ors(100000), ands(100000)}) {
        reject(condition, limit);
    }
}

void test_keys_columns_and_aggregates() {
    const auto key = parse_sort_key("id desc nulls first, name", schema());
    require(key.size() == 2 && key[0].index == 0 && key[0].direction == SortDirection::Descending &&
            key[0].null_order == NullOrder::First && key[1].index == 1 &&
            key[1].direction == SortDirection::Ascending && key[1].null_order == NullOrder::Last,
            "the sort key was misread");
    require_rejected([] { (void)parse_sort_key("id sideways", schema()); }, "unexpected 'sideways'");
    require_rejected([] { (void)parse_sort_key("id nulls middle", schema()); }, "FIRST or LAST");
    require(parse_columns("name, id", schema()) == std::vector<std::size_t>{1, 0}, "the column list was misread");
    const auto aggregates = parse_aggregates("count(*), count(name), sum(id) as total, avg(score) as mean", schema());
    require(aggregates.size() == 4 && aggregates[0].function == AggregateFunction::CountRows &&
            aggregates[0].name == "count" && aggregates[1].name == "count_name" && aggregates[1].column == 1 &&
            aggregates[2].function == AggregateFunction::Sum && aggregates[2].name == "total" &&
            aggregates[3].function == AggregateFunction::Average && aggregates[3].name == "mean",
            "the aggregate list was misread");
    require_rejected([] { (void)parse_aggregates("sum(*)", schema()); }, "only count accepts *");
    require_rejected([] { (void)parse_aggregates("median(id)", schema()); }, "unknown aggregate 'median'");
    require_rejected([] { (void)parse_aggregates("count(nope)", schema()); }, "unknown column 'nope'");
    require_rejected([] { (void)parse_aggregates("sum id", schema()); }, "expected an aggregate");
}

}

int main() {
    return rqe::test::run_tests({
        {"schemas", test_schemas},
        {"conditions", test_conditions},
        {"condition errors", test_condition_errors},
        {"condition depth", test_condition_depth},
        {"keys, columns and aggregates", test_keys_columns_and_aggregates},
    });
}
