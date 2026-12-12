#ifndef RQE_SQL_SESSION_HPP
#define RQE_SQL_SESSION_HPP

#include "rqe/data/value.hpp"
#include "rqe/execution/execution_context.hpp"
#include "rqe/execution/plan.hpp"
#include "rqe/sql/ast.hpp"
#include "rqe/sql/catalog.hpp"
#include "rqe/sql/planner.hpp"
#include "rqe/sql/statistics.hpp"

#include <cstddef>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace rqe::sql {

struct SessionOptions {
    std::filesystem::path data_root = "rqe-data";
    std::size_t memory_bytes = 64 * 1024 * 1024;
    bool witnessed = true;
    bool hash_joins = false;
};

// What a statement produced: a message for a change, or a plan whose rows the caller prints or saves.
struct StatementResult {
    std::string message;
    std::unique_ptr<Plan> plan;
    std::string into;
};

// Runs SQL statements against a catalog, one budget of memory_bytes per statement.
// Changes to a table are written to a new file that replaces the old one only once every constraint holds, so a failed statement leaves the table as it was.
class Session {
public:
    explicit Session(SessionOptions options);

    // Throws invalid_argument for an error in the statement, and lets errors while running propagate.
    StatementResult execute(const Statement& statement);

    // A context with this session's budget and settings, for running a returned plan.
    [[nodiscard]] ExecutionContext make_context() const;

    [[nodiscard]] const std::string& database() const noexcept;
    [[nodiscard]] SessionOptions& options() noexcept;
    [[nodiscard]] Catalog& catalog() noexcept;

    // The CSV buffer size and witness settings plans use, derived from the budget as the run command derives them.
    [[nodiscard]] std::size_t buffer_bytes() const noexcept;

    // Runs a plan and returns at most max_rows rows, with strings copied out of the plan's budget.
    [[nodiscard]] std::vector<std::vector<Value>> run_rows(const Plan& plan, std::size_t max_rows) const;

    // What the plans the last statement ran itself measured, such as subqueries while planning and the rows a change wrote.
    [[nodiscard]] const StatementStats& statement_stats() const noexcept;

private:
    [[nodiscard]] std::string require_database() const;
    [[nodiscard]] PlannerContext planner_context() const;
    StatementResult create_table(const CreateTable& create);
    StatementResult insert(const Insert& insert);
    StatementResult update(const Update& update);
    StatementResult remove(const Delete& remove);
    // Builds a statement's result from the rows its staging wrote, before the table changes.
    // A change that finished is then never reported as failed, since nothing after it allocates.
    using Report = std::function<StatementResult(std::uint64_t rows)>;
    // Appends the rows of a plan shaped like the table, after checking UNIQUE over the old and new rows together.
    StatementResult append(const TableInfo& table, const Plan& rows, const Report& report);
    // Replaces a table's file with the rows of a plan shaped like it.
    StatementResult rewrite(const TableInfo& table, const Plan& rows, const Report& report);
    void check_unique(const TableInfo& table, const std::vector<std::filesystem::path>& files) const;

    SessionOptions options_;
    Catalog catalog_;
    std::string database_;
    mutable StatementStats stats_;
};

}

#endif
