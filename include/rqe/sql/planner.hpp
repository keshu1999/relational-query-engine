#ifndef RQE_SQL_PLANNER_HPP
#define RQE_SQL_PLANNER_HPP

#include "rqe/execution/plan.hpp"
#include "rqe/operator/filter.hpp"
#include "rqe/sql/ast.hpp"
#include "rqe/sql/catalog.hpp"
#include "rqe/sql/expression.hpp"
#include "query_plans.hpp"

#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace rqe::sql {

// Runs a plan and returns at most max_rows rows, copied out of the plan's budget.
using SubqueryRunner = std::function<std::vector<std::vector<Value>>(const Plan& plan, std::size_t max_rows)>;

// What planning needs from the session: the catalog and current database, witness and join settings, the CSV buffer size, and a way to run subqueries.
struct PlannerContext {
    const Catalog& catalog;
    std::string database;
    queries::QueryOptions options;
    bool hash_joins = false;
    std::size_t buffer_bytes = 65536;
    SubqueryRunner run;
};

// A query plan with its output column names, and the file the query asked to write with INTO.
struct PlannedQuery {
    std::unique_ptr<Plan> plan;
    std::string into;
};

// The rows of INSERT ... SELECT, and which of their columns hold only a bare NULL, which fits a column of any type.
struct InsertSource {
    std::unique_ptr<Plan> plan;
    std::vector<bool> untyped_nulls;
};

// Builds a physical plan over the engine's operators, throwing invalid_argument with the position of the first unsupported or wrong part.
// Joins and IN or EXISTS conditions need equality keys, and WHERE conditions on one table move below the joins.
// ORDER BY puts NULLs first ascending and last descending, as in SQLite.
[[nodiscard]] PlannedQuery plan_query(const Query& query, const PlannerContext& context);

// Plans the query of INSERT ... SELECT, as plan_query does, and marks its columns that hold only a bare NULL.
[[nodiscard]] InsertSource plan_insert_source(const Query& query, const PlannerContext& context);

// Binds an expression whose subqueries run once now and become values, as UPDATE and DELETE need before they rewrite a table.
[[nodiscard]] BoundPtr bind_with_subqueries(const Expr& expr, const Scope& scope, const PlannerContext& context);

// A predicate for a FilterPlan from a bound condition, true only where the condition is TRUE.
[[nodiscard]] RowPredicate predicate_of(BoundPtr condition);

}

#endif
