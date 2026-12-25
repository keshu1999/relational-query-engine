#ifndef RQE_EXPRESSION_PARSE_HPP
#define RQE_EXPRESSION_PARSE_HPP

#include "rqe/data/schema.hpp"
#include "rqe/expression/condition.hpp"
#include "rqe/grouping/grouping.hpp"
#include "rqe/sort/sort_key.hpp"

#include <cstddef>
#include <string_view>
#include <vector>

namespace rqe {

// Text forms of schemas, conditions, keys and aggregates, as the command-line driver accepts them.
// Every parser throws invalid_argument naming the offending text, and column names resolve against the given schema.

// The most levels a condition may nest, since evaluating it walks it recursively on the stack.
// Each AND, OR, NOT and pair of parentheses adds one level.
inline constexpr std::size_t max_condition_depth = 500;

// A comma-separated list of name:type columns, where type is int64, double, boolean or string and a trailing ? makes the column nullable.
[[nodiscard]] Schema parse_schema(std::string_view text);

// A WHERE-style condition with =, !=, <>, <, <=, >, >=, IS [NOT] NULL, AND, OR, NOT and parentheses.
// Literals are integers, decimals, 'quoted strings' with '' for a quote, true and false, and each takes its column's type.
// Keywords ignore case, and AND binds tighter than OR, as in SQL.
// A condition deeper than max_condition_depth is rejected.
[[nodiscard]] Condition parse_condition(std::string_view text, const Schema& schema);

// Comma-separated columns, each optionally followed by asc or desc and by nulls first or nulls last.
[[nodiscard]] SortKey parse_sort_key(std::string_view text, const Schema& schema);

// Comma-separated column names in order.
[[nodiscard]] std::vector<std::size_t> parse_columns(std::string_view text, const Schema& schema);

// Comma-separated count(*), count(c), sum(c), min(c), max(c) and avg(c), each optionally followed by as name.
[[nodiscard]] std::vector<Aggregate> parse_aggregates(std::string_view text, const Schema& schema);

}

#endif
