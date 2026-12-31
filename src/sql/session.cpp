#include "rqe/sql/session.hpp"
#include "rqe/execution/memory_budget.hpp"
#include "rqe/operator/csv_scan.hpp"
#include "rqe/operator/limit.hpp"
#include "rqe/operator/project.hpp"
#include "rqe/operator/scan.hpp"
#include "rqe/operator/sort.hpp"
#include "rqe/project/execution_options.hpp"
#include "rqe/sql/csv_schema.hpp"
#include "rqe/sql/expression.hpp"
#include "rqe/sql/operators.hpp"
#include "rqe/sql/planner.hpp"
#include "rqe/sql/text.hpp"
#include "rqe/storage/csv.hpp"
#include "rqe/storage/failure.hpp"
#include "rqe/storage/publish_file.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cctype>
#include <charconv>
#include <cstdint>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <string>
#include <system_error>
#include <variant>
#include <vector>

namespace rqe::sql {

namespace fs = std::filesystem;

namespace {

std::string plural(std::uint64_t count, const char* noun) {
    return std::to_string(count) + " " + noun + (count == 1 ? "" : "s");
}

Value detach(const Value& value) {
    if (const auto* text = std::get_if<ValueString>(&value.storage())) {
        return Value{std::string_view{text->data(), text->size()}};
    }
    if (value.is_null()) {
        return Value::null(value.type());
    }
    if (const auto* integer = std::get_if<std::int64_t>(&value.storage())) {
        return Value{*integer};
    }
    if (const auto* real = std::get_if<double>(&value.storage())) {
        return Value{*real};
    }
    return Value{std::get<bool>(value.storage())};
}

Scope table_scope(const TableInfo& table) {
    Scope scope;
    for (std::size_t i = 0; i < table.schema.column_count(); i++) {
        const auto& column = table.schema.column(i);
        scope.push_back(ScopeColumn{table.name, column.name, column.type, column.nullable});
    }
    return scope;
}

std::size_t column_index(const TableInfo& table, const std::string& name) {
    for (std::size_t i = 0; i < table.schema.column_count(); i++) {
        if (lower_case(table.schema.column(i).name) == lower_case(name)) {
            return i;
        }
    }
    throw std::invalid_argument("table " + table.name + " has no column '" + name + "'");
}

// The table positions an INSERT writes, in the order its values come: every column when it lists none, or else the listed ones.
// Throws for a column listed twice, and for a NOT NULL column the INSERT leaves out.
std::vector<std::size_t> insert_targets(const TableInfo& table, const std::vector<std::string>& listed) {
    const std::size_t width = table.schema.column_count();
    std::vector<std::size_t> targets;
    if (listed.empty()) {
        for (std::size_t i = 0; i < width; i++) {
            targets.push_back(i);
        }
    } else {
        for (const auto& name : listed) {
            const std::size_t index = column_index(table, name);
            if (std::find(targets.begin(), targets.end(), index) != targets.end()) {
                throw std::invalid_argument("column '" + name + "' is listed twice");
            }
            targets.push_back(index);
        }
    }
    for (std::size_t i = 0; i < width; i++) {
        if (!table.schema.column(i).nullable && std::find(targets.begin(), targets.end(), i) == targets.end()) {
            throw std::invalid_argument("NOT NULL constraint failed for column " + table.schema.column(i).name +
                                        ", which the INSERT leaves out");
        }
    }
    return targets;
}

BoundPtr column_ref(std::size_t index, const Column& column) {
    return bind_column(index, column.type, column.nullable);
}

BoundPtr null_of(DataType type) {
    auto bound = std::make_shared<Bound>();
    bound->kind = Bound::Kind::Literal;
    bound->type = type;
    bound->nullable = true;
    bound->untyped_null = true;
    bound->literal = Value::null(type);
    return bound;
}

void require_condition(const Bound& bound) {
    if (!bound.untyped_null && bound.type != DataType::Boolean) {
        throw std::invalid_argument("WHERE needs a condition, not a " + sql_type_name(bound.type) + " value");
    }
}

std::unique_ptr<Plan> table_scan(const TableInfo& table, std::size_t buffer_bytes) {
    return std::make_unique<CsvScanPlan>(table.schema, table.data, CsvOptions{}, buffer_bytes);
}

// Adds to a finished statement's confirmation where a file the system refused to remove remains, so the user can remove it.
// Nothing is noted when the path is empty, and running out of memory drops only the note, never the statement's success.
void note_leftover(StatementResult& result, const char* what, const fs::path& path) noexcept {
    if (path.empty()) {
        return;
    }
    try {
        std::string message = result.message;
        if (!message.empty() && message.back() == '.') {
            message.pop_back();
        }
        message += std::string{", but "} + what + " could not be removed: " + path.string() + ".";
        result.message.swap(message);
    } catch (...) {
    }
}

// Removes a scratch file when it goes out of scope, leaving one the system refuses to remove exactly as it is.
class Scratch {
public:
    explicit Scratch(fs::path path) : path_(std::move(path)) {}
    Scratch(const Scratch&) = delete;
    Scratch& operator=(const Scratch&) = delete;
    ~Scratch() {
        if (written_ && !discarded_) {
            (void)discard_file(path_);
        }
    }
    // Records that the file exists, which writing the staged rows makes true only once the write succeeds.
    void written() noexcept {
        written_ = true;
    }
    [[nodiscard]] const fs::path& path() const noexcept {
        return path_;
    }
    // Removes the file now, as the last attempt, and returns a refusal so that what the caller reports is the final state.
    [[nodiscard]] std::error_code discard() noexcept {
        if (!written_ || discarded_) {
            return {};
        }
        discarded_ = true;
        return discard_file(path_);
    }
    // Marks the file as renamed into place, so nothing removes it or names it as left behind.
    void consumed() noexcept {
        discarded_ = true;
    }

private:
    fs::path path_;
    bool written_ = false;
    bool discarded_ = false;
};

// Rethrows the failure being handled after a last removal of the statement's scratch file, naming the file if the system refuses.
[[noreturn]] void rethrow_after_scratch(Scratch& scratch) {
    if (const std::error_code error = scratch.discard()) {
        rethrow_adding(left_behind("scratch file", scratch.path(), error));
    }
    throw;
}

}

Session::Session(SessionOptions options) : options_(std::move(options)), catalog_(options_.data_root) {}

ExecutionContext Session::make_context() const {
    return ExecutionContext{project::make_execution_options(options_.memory_bytes)};
}

const std::string& Session::database() const noexcept {
    return database_;
}

SessionOptions& Session::options() noexcept {
    return options_;
}

Catalog& Session::catalog() noexcept {
    return catalog_;
}

std::size_t Session::buffer_bytes() const noexcept {
    return std::clamp<std::size_t>(options_.memory_bytes / 16, 64, std::max<std::size_t>(project::ssd_page_bytes(), 64));
}

std::vector<std::vector<Value>> Session::run_rows(const Plan& plan, std::size_t max_rows) const {
    ExecutionContext context = make_context();
    auto iterator = plan.make_iterator(context);
    std::vector<std::vector<Value>> rows;
    iterator->open();
    try {
        Row row;
        while (rows.size() < max_rows && iterator->next(row)) {
            std::vector<Value> values;
            for (std::size_t i = 0; i < row.column_count(); i++) {
                values.push_back(detach(row.value(i)));
            }
            rows.push_back(std::move(values));
        }
    } catch (...) {
        try {
            iterator->close();
        } catch (...) {
        }
        throw;
    }
    iterator->close();
    stats_.add(context);
    return rows;
}

const StatementStats& Session::statement_stats() const noexcept {
    return stats_;
}

PlannerContext Session::planner_context() const {
    PlannerContext context{catalog_, database_, {}, options_.hash_joins, buffer_bytes(),
                           [this](const Plan& plan, std::size_t max_rows) { return run_rows(plan, max_rows); }};
    context.options.witnessed = options_.witnessed;
    // Each distinct or grouping witness pair charges four filters of filter_bits / 8 bytes, so small budgets get smaller filters.
    context.options.witness_filter_bits =
        std::clamp<std::size_t>(std::bit_floor(options_.memory_bytes / 8), 64, std::size_t{1} << 15);
    return context;
}

std::string Session::require_database() const {
    if (database_.empty()) {
        throw std::invalid_argument("no database selected, so run USE name first");
    }
    return database_;
}

StatementResult Session::execute(const Statement& statement) {
    stats_ = {};
    // Every statement that changes the catalog builds its result first, so a finished change is never reported as failed.
    return std::visit([this](const auto& node) -> StatementResult {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, CreateDatabase>) {
            const std::string name = lower_case(node.name);
            StatementResult result{"Database " + name + (catalog_.has_database(node.name) ? " already exists." : " created."), nullptr, ""};
            catalog_.create_database(node.name, node.if_not_exists);
            return result;
        } else if constexpr (std::is_same_v<T, DropDatabase>) {
            const std::string name = lower_case(node.name);
            if (node.if_exists && !catalog_.has_database(node.name)) {
                return {"Database " + name + " does not exist.", nullptr, ""};
            }
            StatementResult result{"Database " + name + " dropped.", nullptr, ""};
            const bool current = name == database_;
            const fs::path left = catalog_.drop_database(node.name, node.if_exists);
            if (current) {
                database_.clear();
            }
            note_leftover(result, "some of its files", left);
            return result;
        } else if constexpr (std::is_same_v<T, UseDatabase>) {
            if (!catalog_.has_database(node.name)) {
                throw std::invalid_argument("unknown database '" + node.name + "'");
            }
            std::string name = lower_case(node.name);
            StatementResult result{"Using database " + name + ".", nullptr, ""};
            database_ = std::move(name);
            return result;
        } else if constexpr (std::is_same_v<T, CreateTable>) {
            return create_table(node);
        } else if constexpr (std::is_same_v<T, DropTable>) {
            const std::string database = require_database();
            if (node.if_exists && !catalog_.has_table(database, node.name)) {
                return {"Table " + lower_case(node.name) + " does not exist.", nullptr, ""};
            }
            StatementResult result{"Table " + lower_case(node.name) + " dropped.", nullptr, ""};
            const fs::path left = catalog_.drop_table(database, node.name, node.if_exists);
            note_leftover(result, "its data file", left);
            return result;
        } else if constexpr (std::is_same_v<T, Insert>) {
            return insert(node);
        } else if constexpr (std::is_same_v<T, Update>) {
            return update(node);
        } else if constexpr (std::is_same_v<T, Delete>) {
            return remove(node);
        } else if constexpr (std::is_same_v<T, ShowDatabases> || std::is_same_v<T, ShowTables>) {
            const bool tables = std::is_same_v<T, ShowTables>;
            const auto names = tables ? catalog_.tables(require_database()) : catalog_.databases();
            std::vector<Row> rows;
            for (const auto& name : names) {
                rows.push_back(Row{{Value{std::string_view{name}}}});
            }
            return {"", std::make_unique<ScanPlan>(Schema{{{tables ? "table" : "database", DataType::String}}}, std::move(rows)),
                    ""};
        } else if constexpr (std::is_same_v<T, Describe>) {
            const TableInfo table = catalog_.table(require_database(), node.table);
            std::vector<Row> rows;
            for (std::size_t i = 0; i < table.schema.column_count(); i++) {
                const auto& column = table.schema.column(i);
                rows.push_back(Row{{Value{std::string_view{column.name}}, Value{std::string_view{sql_type_name(column.type)}},
                                    Value{column.nullable}, Value{static_cast<bool>(table.unique[i])}}});
            }
            Schema schema{{{"column", DataType::String}, {"type", DataType::String}, {"nullable", DataType::Boolean},
                           {"unique", DataType::Boolean}}};
            return {"", std::make_unique<ScanPlan>(std::move(schema), std::move(rows)), ""};
        } else {
            PlannedQuery planned = plan_query(*node.query, planner_context());
            return {"", std::move(planned.plan), planned.into};
        }
    }, statement);
}

void Session::check_unique(const TableInfo& table, const std::vector<fs::path>& files) const {
    for (std::size_t i = 0; i < table.schema.column_count(); i++) {
        if (!table.unique[i]) {
            continue;
        }
        std::vector<std::unique_ptr<Plan>> parts;
        for (const auto& file : files) {
            parts.push_back(std::make_unique<CsvScanPlan>(table.schema, file, CsvOptions{}, buffer_bytes()));
        }
        std::unique_ptr<Plan> plan = std::make_unique<ConcatPlan>(std::move(parts));
        plan = std::make_unique<ProjectPlan>(std::move(plan), std::vector<std::size_t>{i});
        const Column& column = table.schema.column(i);
        auto not_null = std::make_shared<Bound>();
        not_null->kind = Bound::Kind::IsNull;
        not_null->type = DataType::Boolean;
        not_null->negated = true;
        not_null->args.push_back(column_ref(0, column));
        plan = std::make_unique<FilterPlan>(std::move(plan), predicate_of(not_null));
        plan = std::make_unique<SortPlan>(std::move(plan), SortKey{KeyColumn{0}},
                                          Grouping::aggregate({Aggregate::count_rows("n")}));
        plan = std::make_unique<FilterPlan>(std::move(plan), [](const Row& row) {
            return std::get<std::int64_t>(row.value(1).storage()) > 1;
        });
        const auto duplicates = run_rows(*plan, 1);
        if (!duplicates.empty()) {
            throw std::invalid_argument("UNIQUE constraint failed for column " + column.name + ": " +
                                        display_text(duplicates[0][0]) + " appears " +
                                        display_text(duplicates[0][1]) + " times");
        }
    }
}

StatementResult Session::append(const TableInfo& table, const Plan& rows, const Report& report) {
    Scratch scratch{catalog_.scratch_path(require_database(), table.name)};
    try {
        ExecutionContext context = make_context();
        const std::uint64_t written = write_csv(rows, scratch.path(), context, CsvOptions{}, buffer_bytes());
        scratch.written();
        // Statistics can allocate, so they are collected before the table changes and a finished append is never reported as failed.
        stats_.add(context);
        // No rows leave the table untouched, so neither its constraints nor its file need reading.
        if (written == 0) {
            StatementResult result = report(0);
            if (scratch.discard()) {
                note_leftover(result, "a scratch file", scratch.path());
            }
            return result;
        }
        check_unique(table, {table.data, scratch.path()});
        StatementResult result = report(written);
        append_rows(scratch.path(), table.data, context.memory(), buffer_bytes());
        stats_.note_peak(context.memory().peak_bytes());
        // The staged copy of the new rows is removed now, for the last time, so the note matches what remains.
        if (scratch.discard()) {
            note_leftover(result, "a scratch copy of the new rows", scratch.path());
        }
        return result;
    } catch (...) {
        rethrow_after_scratch(scratch);
    }
}

StatementResult Session::rewrite(const TableInfo& table, const Plan& rows, const Report& report) {
    Scratch scratch{catalog_.scratch_path(require_database(), table.name)};
    try {
        ExecutionContext context = make_context();
        const std::uint64_t written = write_csv(rows, scratch.path(), context, CsvOptions{}, buffer_bytes());
        scratch.written();
        stats_.add(context);
        check_unique(table, {scratch.path()});
        StatementResult result = report(written);
        replace_rows(scratch.path(), table.data);
        return result;
    } catch (...) {
        rethrow_after_scratch(scratch);
    }
}

StatementResult Session::create_table(const CreateTable& create) {
    const std::string database = require_database();
    if (catalog_.has_table(database, create.name)) {
        if (create.if_not_exists) {
            return {"Table " + lower_case(create.name) + " already exists.", nullptr, ""};
        }
        throw std::invalid_argument("table '" + create.name + "' already exists");
    }
    std::vector<bool> unique;
    std::vector<Column> columns;
    for (const auto& definition : create.columns) {
        columns.emplace_back(definition.name, definition.type, !definition.not_null);
        unique.push_back(definition.unique);
    }
    if (create.from_file.empty()) {
        StatementResult result{"Table " + lower_case(create.name) + " created.", nullptr, ""};
        catalog_.create_table(database, create.name, Schema{columns}, unique);
        return result;
    }
    const fs::path source = create.from_file;
    if (!fs::exists(source)) {
        throw std::invalid_argument("cannot find file " + source.string());
    }
    const Schema schema = columns.empty() ? infer_schema(source) : Schema{columns};
    unique.resize(schema.column_count(), false);
    catalog_.check_new_table(database, create.name, schema);
    // Every row is read through the schema into a scratch file first, so a bad row stops the load before the table exists.
    Scratch scratch{catalog_.scratch_path(database, create.name)};
    try {
        CsvOptions input;
        input.delimiter = delimiter_for(source);
        const CsvScanPlan rows{schema, source, input, buffer_bytes()};
        ExecutionContext context = make_context();
        const std::uint64_t written = write_csv(rows, scratch.path(), context, CsvOptions{}, buffer_bytes());
        scratch.written();
        stats_.add(context);
        // Every check runs on the staged rows before anything is published, so a rejected import never shows a table, even briefly.
        check_unique(TableInfo{lower_case(create.name), schema, unique, scratch.path()}, {scratch.path()});
        StatementResult result{"Table " + lower_case(create.name) + " created with " + plural(written, "row") + ".", nullptr, ""};
        catalog_.create_table(database, create.name, schema, unique, scratch.path(), [&scratch] { scratch.consumed(); });
        return result;
    } catch (...) {
        rethrow_after_scratch(scratch);
    }
}

StatementResult Session::insert(const Insert& insert) {
    const TableInfo table = catalog_.table(require_database(), insert.table);
    const std::size_t width = table.schema.column_count();
    const std::vector<std::size_t> targets = insert_targets(table, insert.columns);
    std::unique_ptr<Plan> source;
    Scope source_scope;
    std::vector<bool> untyped_nulls;
    if (insert.query) {
        InsertSource planned = plan_insert_source(*insert.query, planner_context());
        source = std::move(planned.plan);
        untyped_nulls = std::move(planned.untyped_nulls);
        const Schema& schema = source->schema();
        for (std::size_t i = 0; i < schema.column_count(); i++) {
            source_scope.push_back(ScopeColumn{"", schema.column(i).name, schema.column(i).type, schema.column(i).nullable});
        }
        if (schema.column_count() != targets.size()) {
            throw std::invalid_argument("the query returns " + std::to_string(schema.column_count()) + " columns for " +
                                        std::to_string(targets.size()) + " target columns");
        }
    } else {
        // VALUES rows are constant, so each is evaluated once into a row of the target columns.
        MemoryBudget memory{std::numeric_limits<std::size_t>::max() / 4};
        EvalContext evaluation{memory, 0};
        std::vector<Row> rows;
        std::vector<Column> columns;
        for (const auto target : targets) {
            const auto& column = table.schema.column(target);
            columns.emplace_back(column.name, column.type, true);
        }
        for (const auto& values : insert.rows) {
            if (values.size() != targets.size()) {
                throw std::invalid_argument("a VALUES row has " + std::to_string(values.size()) + " values for " +
                                            std::to_string(targets.size()) + " columns");
            }
            std::vector<Value> row;
            for (std::size_t i = 0; i < values.size(); i++) {
                const BoundPtr bound = bind_expression(*values[i], Scope{});
                const auto& column = table.schema.column(targets[i]);
                if (!bound->untyped_null && !assignable(bound->type, column.type)) {
                    throw std::invalid_argument("column " + column.name + " is " + sql_type_name(column.type) +
                                                ", so it cannot take a " + sql_type_name(bound->type) + " value");
                }
                row.push_back(detach(coerce(evaluate(*bound, Row{}, evaluation), column.type, memory)));
            }
            rows.push_back(Row{std::move(row)});
        }
        source = std::make_unique<ScanPlan>(Schema{columns}, std::move(rows));
        for (const auto& column : columns) {
            source_scope.push_back(ScopeColumn{"", column.name, column.type, true});
        }
    }
    // Rows take the table's shape, with NULL in columns the INSERT leaves out, and ComputePlan enforces NOT NULL.
    std::vector<BoundPtr> expressions;
    for (std::size_t i = 0; i < width; i++) {
        const auto found = std::find(targets.begin(), targets.end(), i);
        if (found == targets.end()) {
            expressions.push_back(null_of(table.schema.column(i).type));
            continue;
        }
        const std::size_t position = static_cast<std::size_t>(found - targets.begin());
        const auto& from = source_scope[position];
        const bool untyped = position < untyped_nulls.size() && untyped_nulls[position];
        if (!untyped && !assignable(from.type, table.schema.column(i).type)) {
            throw std::invalid_argument("column " + table.schema.column(i).name + " is " +
                                        sql_type_name(table.schema.column(i).type) + ", so it cannot take " +
                                        sql_type_name(from.type) + " values");
        }
        auto ref = std::make_shared<Bound>();
        ref->kind = Bound::Kind::Column;
        ref->type = from.type;
        ref->nullable = from.nullable;
        ref->column = position;
        expressions.push_back(ref);
    }
    const ComputePlan rows{std::move(source), table.schema, expressions};
    return append(table, rows, [](std::uint64_t inserted) { return StatementResult{plural(inserted, "row") + " inserted.", nullptr, ""}; });
}

StatementResult Session::update(const Update& update) {
    const TableInfo table = catalog_.table(require_database(), update.table);
    const Scope scope = table_scope(table);
    // Subqueries run before the table is rewritten, so they see it as it was, as in standard SQL.
    const PlannerContext context = planner_context();
    BoundPtr condition;
    if (update.where) {
        condition = bind_with_subqueries(*update.where, scope, context);
        require_condition(*condition);
    }
    std::vector<BoundPtr> expressions;
    for (std::size_t i = 0; i < table.schema.column_count(); i++) {
        expressions.push_back(column_ref(i, table.schema.column(i)));
    }
    std::vector<bool> assigned(table.schema.column_count(), false);
    for (const auto& [name, value] : update.assignments) {
        const std::size_t index = column_index(table, name);
        if (assigned[index]) {
            throw std::invalid_argument("column '" + name + "' is set twice");
        }
        assigned[index] = true;
        const Column& column = table.schema.column(index);
        BoundPtr bound = bind_with_subqueries(*value, scope, context);
        if (!bound->untyped_null && !assignable(bound->type, column.type)) {
            throw std::invalid_argument("column " + column.name + " is " + sql_type_name(column.type) +
                                        ", so it cannot take a " + sql_type_name(bound->type) + " value");
        }
        if (condition) {
            auto choice = std::make_shared<Bound>();
            choice->kind = Bound::Kind::Case;
            choice->type = column.type;
            choice->nullable = true;
            choice->args = {nullptr, condition, bound, column_ref(index, column)};
            bound = choice;
        }
        expressions[index] = bound;
    }
    std::uint64_t affected = 0;
    {
        std::unique_ptr<Plan> matching = table_scan(table, buffer_bytes());
        if (condition) {
            matching = std::make_unique<FilterPlan>(std::move(matching), predicate_of(condition));
        }
        const GlobalAggregatePlan count{std::move(matching), {Aggregate::count_rows("n")}};
        affected = static_cast<std::uint64_t>(std::get<std::int64_t>(run_rows(count, 1).at(0).at(0).storage()));
    }
    const ComputePlan rows{table_scan(table, buffer_bytes()), table.schema, expressions};
    return rewrite(table, rows, [affected](std::uint64_t) { return StatementResult{plural(affected, "row") + " updated.", nullptr, ""}; });
}

StatementResult Session::remove(const Delete& remove) {
    const TableInfo table = catalog_.table(require_database(), remove.table);
    BoundPtr condition;
    if (remove.where) {
        condition = bind_with_subqueries(*remove.where, table_scope(table), planner_context());
        require_condition(*condition);
    }
    const GlobalAggregatePlan count{table_scan(table, buffer_bytes()), {Aggregate::count_rows("n")}};
    const auto before = static_cast<std::uint64_t>(std::get<std::int64_t>(run_rows(count, 1).at(0).at(0).storage()));
    const RowPredicate matches = condition ? predicate_of(condition) : RowPredicate{[](const Row&) { return true; }};
    const FilterPlan kept{table_scan(table, buffer_bytes()), [matches](const Row& row) { return !matches(row); }};
    return rewrite(table, kept, [before](std::uint64_t after) {
        return StatementResult{plural(before - after, "row") + " deleted.", nullptr, ""};
    });
}

}
