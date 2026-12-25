#ifndef RQE_SQL_EXPRESSION_HPP
#define RQE_SQL_EXPRESSION_HPP

#include "rqe/data/data_type.hpp"
#include "rqe/data/row.hpp"
#include "rqe/data/value.hpp"
#include "rqe/execution/memory_budget.hpp"
#include "rqe/sql/ast.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace rqe::sql {

// A column visible to an expression: its table or alias, its name, and its type, at the position it has in the input row.
struct ScopeColumn {
    std::string table;
    std::string name;
    DataType type = DataType::String;
    bool nullable = true;
};

using Scope = std::vector<ScopeColumn>;

struct Bound;
using BoundPtr = std::shared_ptr<const Bound>;

// An expression whose columns are resolved to input positions and whose result type is known.
// An untyped expression is always NULL, as a bare NULL literal, NULL + 1, and MAX(NULL) are.
// It takes the type of whatever it meets, so it fits any column, as a NULL does in SQLite.
struct Bound {
    enum class Kind { Literal, Column, Rownum, Not, Negate, And, Or, Arithmetic, Concat, Compare, IsNull, Between, InList,
                      Like, Case, Function };
    Kind kind = Kind::Literal;
    DataType type = DataType::Int64;
    bool nullable = false;
    bool untyped_null = false;
    std::optional<Value> literal;
    std::size_t column = 0;
    std::string op;
    bool negated = false;
    std::vector<BoundPtr> args;
};

// What evaluation needs besides the row: the budget new strings are charged to, and the current row number for ROWNUM.
struct EvalContext {
    MemoryBudget& memory;
    std::int64_t rownum = 0;
};

// A binder hook sees every node first and may return its own binding, which is how aggregates and subqueries are replaced.
using BindHook = std::function<BoundPtr(const Expr&)>;

// Resolves names against the scope and checks types, throwing invalid_argument with the expression's line and column.
[[nodiscard]] BoundPtr bind_expression(const Expr& expr, const Scope& scope, const BindHook& hook = {});

// A literal bound expression, used where a subquery's result replaces it.
[[nodiscard]] BoundPtr bind_literal(Value value);

// An untyped NULL literal, as a bare NULL binds, used where a subquery of bare NULLs replaces it.
[[nodiscard]] BoundPtr bind_untyped_null();

// A bound reference to an input column of the given type.
[[nodiscard]] BoundPtr bind_column(std::size_t index, DataType type, bool nullable);

// Whether two bound expressions match in every node, so two spellings of one expression, such as h.k and k, can share a column.
[[nodiscard]] bool same_bound(const Bound& left, const Bound& right);

// A value as the shell shows it, with NULL for a missing value and shortest exact text for doubles.
[[nodiscard]] std::string display_text(const Value& value);

// Evaluates under SQL's three-valued logic, so a comparison with NULL is NULL, and returns a value of the bound type.
// Integer overflow throws overflow_error, and division or remainder by zero gives NULL.
[[nodiscard]] Value evaluate(const Bound& expr, const Row& row, EvalContext& context);

// Whether a predicate's value is TRUE, as a WHERE clause requires.
[[nodiscard]] bool is_true(const Value& value);

// Converts a value to a column type: integers widen to doubles, NULL takes the type, and anything else must already match.
[[nodiscard]] Value coerce(const Value& value, DataType type, MemoryBudget& memory);

// Whether a value of one type can be stored in a column of another.
[[nodiscard]] bool assignable(DataType from, DataType to) noexcept;

// A readable text form, used to name computed columns.
[[nodiscard]] std::string canonical(const Expr& expr);
// An encoding of the expression tree, with every node's kind, flags, names, typed literal, and bracketed children.
// Two expressions share it only when they are the same tree apart from unary plus signs, which a subquery's text keeps.
// So the planner matches aggregates, GROUP BY keys, and ORDER BY items by it.
[[nodiscard]] std::string identity(const Expr& expr);

// The expression under any unary plus signs, which change no value.
[[nodiscard]] const Expr& without_plus(const Expr& expr) noexcept;

// Where a column reference reads in the input, or nothing for a name that does not resolve there.
using ColumnPosition = std::function<std::optional<std::size_t>(const Expr&)>;

// The same encoding, except that a column is encoded by its position in the input, or else by its lower-cased spelling.
// So k, K, and h.k share it, while a subquery keeps its exact text, since its columns resolve against its own tables.
[[nodiscard]] std::string identity(const Expr& expr, const ColumnPosition& position);

// The SQL spelling of a column type, as DESCRIBE shows it.
[[nodiscard]] std::string sql_type_name(DataType type);

// Whether the expression calls COUNT, SUM, MIN, MAX or AVG anywhere outside a subquery.
[[nodiscard]] bool has_aggregate(const Expr& expr);

// Whether the expression holds a subquery anywhere, as IN, EXISTS, ANY, ALL, or a scalar subquery.
[[nodiscard]] bool has_subquery(const Expr& expr);

// Whether a function name is one of the aggregates.
[[nodiscard]] bool is_aggregate_name(const std::string& name);

}

#endif
