#ifndef RQE_SQL_PARSER_HPP
#define RQE_SQL_PARSER_HPP

#include "rqe/sql/ast.hpp"

#include <cstddef>
#include <string_view>
#include <vector>

namespace rqe::sql {

// The most levels a statement may nest, since planning and running it walk it recursively on the stack.
// Each operator, function call, CASE, sign, pair of parentheses, joined table and set operation adds one level.
inline constexpr std::size_t max_statement_depth = 500;

// The levels each subquery adds, since planning and running one nests far more deeply than an operator does.
inline constexpr std::size_t subquery_levels = 10;

// Parses statements separated by semicolons, where a final semicolon is optional.
// Throws invalid_argument with the line and column of the first syntax error, or of where a statement passes max_statement_depth.
[[nodiscard]] std::vector<Statement> parse_statements(std::string_view text);

// Whether the text holds at least one complete statement and ends with a semicolon outside strings and comments, so a shell knows when to stop reading lines.
[[nodiscard]] bool ends_statement(std::string_view text);

}

#endif
