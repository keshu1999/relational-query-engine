#ifndef RQE_SQL_PARSER_HPP
#define RQE_SQL_PARSER_HPP

#include "rqe/sql/ast.hpp"

#include <string_view>
#include <vector>

namespace rqe::sql {

// Parses statements separated by semicolons, where a final semicolon is optional.
// Throws invalid_argument with the line and column of the first syntax error.
[[nodiscard]] std::vector<Statement> parse_statements(std::string_view text);

// Whether the text holds at least one complete statement and ends with a semicolon outside strings and comments, so a shell knows when to stop reading lines.
[[nodiscard]] bool ends_statement(std::string_view text);

}

#endif
