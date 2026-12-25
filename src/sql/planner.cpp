#include "rqe/sql/planner.hpp"
#include "rqe/operator/csv_scan.hpp"
#include "rqe/operator/limit.hpp"
#include "rqe/operator/project.hpp"
#include "rqe/operator/scan.hpp"
#include "rqe/sql/lexer.hpp"
#include "rqe/sql/operators.hpp"
#include "rqe/sql/text.hpp"
#include "witnessing.hpp"

#include <algorithm>
#include <cctype>
#include <limits>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace rqe::sql {

namespace {

using queries::witnessed_filter;
using queries::witnessed_in_sort;
using queries::witnessed_in_stream;
using queries::witnessed_join;
using queries::witnessed_hash_join;
using queries::witnessed_sort;

[[noreturn]] void fail_at(const Expr& expr, const std::string& message) {
    throw std::invalid_argument(located(Token{TokenKind::End, "", expr.line, expr.column}, message));
}

// A column that only selects a bare NULL is untyped, so like the NULL literal it fits any type, and is marked in untyped_nulls.
struct Relation {
    std::unique_ptr<Plan> plan;
    Scope scope;
    std::vector<bool> untyped_nulls;
};

bool untyped_null(const Relation& relation, std::size_t column) {
    return column < relation.untyped_nulls.size() && relation.untyped_nulls[column];
}

Scope scope_of(const Schema& schema, const std::string& table) {
    Scope scope;
    for (std::size_t i = 0; i < schema.column_count(); i++) {
        const auto& column = schema.column(i);
        scope.push_back(ScopeColumn{table, column.name, column.type, column.nullable});
    }
    return scope;
}

// Plans keep their own names, so only types and nullability are taken from them after a join.
void refresh(Relation& relation) {
    const Schema& schema = relation.plan->schema();
    for (std::size_t i = 0; i < relation.scope.size(); i++) {
        relation.scope[i].type = schema.column(i).type;
        relation.scope[i].nullable = schema.column(i).nullable;
    }
}

void flatten(const Expr* expr, std::vector<const Expr*>& conjuncts) {
    if (!expr) {
        return;
    }
    expr = &without_plus(*expr);
    if (expr->kind == ExprKind::Binary && expr->name == "AND") {
        flatten(expr->args[0].get(), conjuncts);
        flatten(expr->args[1].get(), conjuncts);
    } else {
        conjuncts.push_back(expr);
    }
}

std::optional<std::size_t> resolve(const Expr& column, const Scope& scope) {
    std::optional<std::size_t> found;
    for (std::size_t i = 0; i < scope.size(); i++) {
        if (same_name(scope[i].name, column.name) && (column.table.empty() || same_name(scope[i].table, column.table))) {
            if (found) {
                fail_at(column, "column '" + column.name + "' is ambiguous, so qualify it as table." + column.name);
            }
            found = i;
        }
    }
    return found;
}

void columns_in(const Expr& expr, std::vector<const Expr*>& columns) {
    if (expr.kind == ExprKind::Column) {
        columns.push_back(&expr);
    }
    for (const auto& arg : expr.args) {
        if (arg) {
            columns_in(*arg, columns);
        }
    }
}

bool contains(const Expr& expr, bool (*test)(const Expr&)) {
    if (test(expr)) {
        return true;
    }
    for (const auto& arg : expr.args) {
        if (arg && contains(*arg, test)) {
            return true;
        }
    }
    return false;
}

bool is_subquery(const Expr& expr) {
    return expr.kind == ExprKind::InQuery || expr.kind == ExprKind::Exists || expr.kind == ExprKind::Quantified ||
           expr.kind == ExprKind::Subquery;
}

bool is_rownum(const Expr& expr) {
    return expr.kind == ExprKind::Rownum;
}

// A reference to a column that holds only bare NULLs stays untyped, as the NULL it reads would be.
BoundPtr column_ref(std::size_t index, const ScopeColumn& column, bool untyped = false) {
    auto bound = std::const_pointer_cast<Bound>(bind_column(index, column.type, column.nullable));
    bound->untyped_null = untyped;
    return bound;
}

// Whether a column resolves in a scope, where an ambiguous name counts as resolved because it names a column there.
bool resolves(const Expr& column, const Scope& scope) {
    try {
        return resolve(column, scope).has_value();
    } catch (const std::invalid_argument&) {
        return true;
    }
}

// Where a column reads in a scope, for comparing expressions by meaning, where an ambiguous name keeps its spelling and so matches no position.
// Each column node is looked up once, since encoding a nested expression meets the same columns at every level.
ColumnPosition position_in(std::shared_ptr<const Scope> scope) {
    auto known = std::make_shared<std::unordered_map<const Expr*, std::optional<std::size_t>>>();
    return [scope = std::move(scope), known](const Expr& column) -> std::optional<std::size_t> {
        if (const auto found = known->find(&column); found != known->end()) {
            return found->second;
        }
        std::optional<std::size_t> position;
        try {
            position = resolve(column, *scope);
        } catch (const std::invalid_argument&) {
        }
        known->emplace(&column, position);
        return position;
    };
}

BoundPtr combine(const std::vector<BoundPtr>& conditions) {
    BoundPtr result;
    for (const auto& condition : conditions) {
        if (!result) {
            result = condition;
            continue;
        }
        auto both = std::make_shared<Bound>();
        both->kind = Bound::Kind::And;
        both->type = DataType::Boolean;
        both->nullable = result->nullable || condition->nullable;
        both->args = {result, condition};
        result = both;
    }
    return result;
}

std::string output_name(const SelectItem& item) {
    if (!item.alias.empty()) {
        return item.alias;
    }
    if (item.expr->kind == ExprKind::Column) {
        return item.expr->name;
    }
    std::string text = canonical(*item.expr);
    // Only parentheses around the whole text go, not the two ends of (a + 1) = ANY (SELECT ...), and none inside quotes count.
    int depth = 0;
    bool quoted = false;
    for (std::size_t i = 0; i < text.size(); i++) {
        if (text[i] == '\'') {
            quoted = !quoted;
        } else if (!quoted && (text[i] == '(' || text[i] == ')')) {
            depth += text[i] == '(' ? 1 : -1;
            if (depth == 0 && i + 1 < text.size()) {
                return text;
            }
        }
    }
    return text.size() > 2 && text.front() == '(' && text.back() == ')' ? text.substr(1, text.size() - 2) : text;
}

bool numeric(DataType type) {
    return type == DataType::Int64 || type == DataType::Double;
}

class Planner {
public:
    explicit Planner(const PlannerContext& context) : context_(context) {}

    Relation query(const Query& query) {
        Relation result;
        if (query.cores.size() == 1) {
            result = plan_core(query.cores.front(), &query.order_by);
        } else {
            result = plan_core(query.cores.front(), nullptr);
            for (std::size_t i = 0; i < query.ops.size(); i++) {
                result = set_operation(std::move(result), plan_core(query.cores[i + 1], nullptr), query.ops[i]);
            }
            if (!query.order_by.empty()) {
                result = order_compound(std::move(result), query.order_by);
            }
        }
        if (query.limit || query.offset) {
            const std::optional<std::uint64_t> limit =
                query.limit ? std::optional<std::uint64_t>{static_cast<std::uint64_t>(std::max<std::int64_t>(*query.limit, 0))}
                            : std::nullopt;
            result.plan = std::make_unique<LimitPlan>(std::move(result.plan), limit,
                                                      static_cast<std::uint64_t>(std::max<std::int64_t>(query.offset.value_or(0), 0)));
        }
        return result;
    }

    BoundPtr bind_now(const Expr& expr, const Scope& scope) const {
        return bind_expression(expr, scope, subquery_hook(scope, {}));
    }

private:
    TableInfo table_info(const TableRef& ref) const {
        if (context_.database.empty()) {
            throw std::invalid_argument("no database selected, so run USE name first");
        }
        return context_.catalog.table(context_.database, ref.name);
    }

    Relation scan(const TableRef& ref) const {
        TableInfo info = table_info(ref);
        Relation relation;
        relation.scope = scope_of(info.schema, ref.alias.empty() ? ref.name : ref.alias);
        relation.plan = std::make_unique<CsvScanPlan>(info.schema, info.data, CsvOptions{}, context_.buffer_bytes);
        return relation;
    }

    std::unique_ptr<Plan> filter(std::unique_ptr<Plan> plan, BoundPtr condition) const {
        return witnessed_filter(std::move(plan), context_.options, predicate_of(std::move(condition)));
    }

    // Join keys must share a type, or both be numbers, which the join compares as DOUBLE.
    static void check_join_key(const ScopeColumn& left, const ScopeColumn& right, const Expr& at) {
        if (left.type != right.type && !(numeric(left.type) && numeric(right.type))) {
            fail_at(at, "join keys " + left.name + " and " + right.name + " have different types (" + sql_type_name(left.type) + " and " +
                            sql_type_name(right.type) + ")");
        }
    }

    Relation join(Relation left, Relation right, MergeJoinMode mode,
                  const std::vector<std::pair<std::size_t, std::size_t>>& keys, const Expr& at) const {
        SortKey left_key;
        SortKey right_key;
        const std::size_t left_width = left.scope.size();
        const std::size_t right_width = right.scope.size();
        for (auto [l, r] : keys) {
            check_join_key(left.scope[l], right.scope[r], at);
            // An INTEGER key meeting a DOUBLE key is compared as DOUBLE, as l = r would be, through a copy that the join's output drops.
            if (left.scope[l].type == DataType::Int64 && right.scope[r].type == DataType::Double) {
                l = add_double(left, l);
            } else if (left.scope[l].type == DataType::Double && right.scope[r].type == DataType::Int64) {
                r = add_double(right, r);
            }
            left_key.emplace_back(l);
            right_key.emplace_back(r);
        }
        Relation result;
        if (context_.hash_joins) {
            result.plan = witnessed_hash_join(std::move(left.plan), std::move(right.plan), left_key, right_key, mode,
                                              context_.options);
        } else {
            result.plan = witnessed_join(witnessed_sort(std::move(left.plan), context_.options, left_key),
                                         witnessed_sort(std::move(right.plan), context_.options, right_key), left_key,
                                         right_key, mode, context_.options);
        }
        const std::size_t left_total = left.scope.size();
        result.scope = std::move(left.scope);
        if (forms_pairs(mode)) {
            result.scope.insert(result.scope.end(), right.scope.begin(), right.scope.end());
        }
        refresh(result);
        if (left_total > left_width || right.scope.size() > right_width) {
            std::vector<std::size_t> kept;
            Scope scope;
            for (std::size_t i = 0; i < result.scope.size(); i++) {
                if (i < left_width || (i >= left_total && i < left_total + right_width)) {
                    kept.push_back(i);
                    scope.push_back(result.scope[i]);
                }
            }
            result.plan = std::make_unique<ProjectPlan>(std::move(result.plan), kept);
            result.scope = std::move(scope);
        }
        return result;
    }

    // Appends a DOUBLE copy of an INTEGER column to compare it with a DOUBLE key, and returns the copy's position.
    static std::size_t add_double(Relation& relation, std::size_t index) {
        std::vector<BoundPtr> expressions;
        std::vector<Column> columns;
        for (std::size_t i = 0; i < relation.scope.size(); i++) {
            expressions.push_back(column_ref(i, relation.scope[i]));
            columns.emplace_back(relation.scope[i].name, relation.scope[i].type, relation.scope[i].nullable);
        }
        const ScopeColumn& source = relation.scope[index];
        auto copy = std::make_shared<Bound>();
        copy->kind = Bound::Kind::Function;
        copy->op = "COALESCE";
        copy->type = DataType::Double;
        copy->nullable = source.nullable;
        copy->args.push_back(column_ref(index, source));
        expressions.push_back(copy);
        columns.emplace_back(source.name, DataType::Double, source.nullable);
        relation.scope.push_back(ScopeColumn{"", "", DataType::Double, source.nullable});
        relation.plan = std::make_unique<ComputePlan>(std::move(relation.plan), Schema{columns}, expressions);
        return relation.scope.size() - 1;
    }

    // Whether a subquery names a column only the outer query has, which only EXISTS joined by AND in WHERE supports.
    bool correlated(const Query& query, const Scope& outer) const {
        for (const auto& core : query.cores) {
            const Scope inner = core.from ? from_scope(core) : Scope{};
            std::vector<const Expr*> columns;
            for (const auto& item : core.items) {
                if (item.expr) {
                    columns_in(*item.expr, columns);
                }
            }
            for (const auto* expr : {core.where.get(), core.having.get()}) {
                if (expr) {
                    columns_in(*expr, columns);
                }
            }
            for (const auto& key : core.group_by) {
                columns_in(*key, columns);
            }
            for (const auto& join : core.joins) {
                if (join.on) {
                    columns_in(*join.on, columns);
                }
            }
            for (const auto* column : columns) {
                if (!resolves(*column, inner) && resolves(*column, outer)) {
                    return true;
                }
            }
        }
        return false;
    }

    void require_uncorrelated(const Expr& at, const Scope& outer) const {
        if (correlated(*at.query, outer)) {
            fail_at(at, "a subquery that refers to the outer query is only supported as EXISTS in the WHERE condition of a SELECT, joined by AND");
        }
    }

    Relation subquery_relation(const Expr& at, const Query& query) const {
        Planner inner{context_};
        Relation relation = inner.query(query);
        if (relation.scope.size() != 1) {
            fail_at(at, "this subquery must return exactly one column");
        }
        return relation;
    }

    // Replaces uncorrelated subqueries inside expressions by their values.
    BindHook subquery_hook(const Scope& scope, const BindHook& next) const {
        return [this, &scope, next](const Expr& expr) -> BoundPtr {
            if (is_subquery(expr)) {
                require_uncorrelated(expr, scope);
                // A grouped query reads a whole group key first, so IN's left side is never bound alone as an ungrouped column.
                if (BoundPtr key = next ? next(expr) : nullptr) {
                    return key;
                }
            }
            if (expr.kind == ExprKind::Subquery) {
                Relation relation = subquery_relation(expr, *expr.query);
                auto rows = context_.run(*relation.plan, 2);
                if (rows.size() > 1) {
                    fail_at(expr, "a subquery used as a value returned more than one row");
                }
                if (untyped_null(relation, 0)) {
                    return bind_untyped_null();
                }
                return bind_literal(rows.empty() ? Value::null(relation.scope[0].type) : std::move(rows[0][0]));
            }
            if (expr.kind == ExprKind::Exists) {
                Relation relation = Planner{context_}.query(*expr.query);
                const bool found = !context_.run(*relation.plan, 1).empty();
                return bind_literal(Value{found != expr.negated});
            }
            if (expr.kind == ExprKind::InQuery) {
                return in_list(expr, expr.negated, scope, next);
            }
            if (expr.kind == ExprKind::Quantified) {
                return quantified(expr, scope, next);
            }
            return next ? next(expr) : nullptr;
        };
    }

    // A value compares with a subquery's column of the same type, or of any type when either side is an untyped NULL.
    static void check_comparable(const Bound& left, const Relation& subquery, const Expr& at) {
        const DataType type = subquery.scope[0].type;
        if (!(left.untyped_null || untyped_null(subquery, 0) || left.type == type || (numeric(left.type) && numeric(type)))) {
            fail_at(at, "cannot compare " + sql_type_name(left.type) + " with " + sql_type_name(type));
        }
    }

    // x IN (subquery) as a list of the subquery's values, for where a semi join cannot go.
    BoundPtr in_list(const Expr& expr, bool negated, const Scope& scope, const BindHook& next) const {
        Relation relation = subquery_relation(expr, *expr.query);
        auto left = bind_expression(*expr.args[0], scope, subquery_hook(scope, next));
        check_comparable(*left, relation, expr);
        // These values live in the plan, outside the budget, so the list is kept small, and the AND form joins instead.
        constexpr std::size_t most = 10000;
        auto rows = context_.run(*relation.plan, most + 1);
        if (rows.size() > most) {
            fail_at(expr, "IN with a subquery of over 10,000 rows is only supported as a WHERE condition joined by AND, with a column on its left");
        }
        auto list = std::make_shared<Bound>();
        list->kind = Bound::Kind::InList;
        list->type = DataType::Boolean;
        list->negated = negated;
        list->args.push_back(std::move(left));
        for (auto& row : rows) {
            list->nullable = list->nullable || row[0].is_null();
            list->args.push_back(bind_literal(std::move(row[0])));
        }
        list->nullable = list->nullable || list->args[0]->nullable;
        return list;
    }

    static BoundPtr connective(Bound::Kind kind, BoundPtr left, BoundPtr right) {
        auto result = std::make_shared<Bound>();
        result->kind = kind;
        result->type = DataType::Boolean;
        result->nullable = true;
        result->args = {std::move(left), std::move(right)};
        return result;
    }

    // x op ANY or ALL (subquery) compares x with the subquery's smallest or largest value, with SQL's rules for empty results and NULLs.
    // = ANY is IN and <> ALL is NOT IN, while = ALL needs both extremes equal to x and <> ANY either one different.
    BoundPtr quantified(const Expr& expr, const Scope& scope, const BindHook& next) const {
        if ((expr.name == "=") != expr.all && (expr.name == "=" || expr.name == "<>")) {
            return in_list(expr, expr.all, scope, next);
        }
        Relation relation = subquery_relation(expr, *expr.query);
        // The left side is bound and checked first, so a misspelled name or a mismatched type is reported even when the subquery is empty.
        BoundPtr left = bind_expression(*expr.args[0], scope, subquery_hook(scope, next));
        check_comparable(*left, relation, expr);
        std::vector<Aggregate> facts{Aggregate::count_rows("n"), Aggregate::count(0, "values"), Aggregate::min(0, "low"),
                                     Aggregate::max(0, "high")};
        const GlobalAggregatePlan summary{std::move(relation.plan), facts};
        std::vector<Value> row = std::move(context_.run(summary, 1).at(0));
        const auto rows = std::get<std::int64_t>(row[0].storage());
        const auto non_null = std::get<std::int64_t>(row[1].storage());
        if (rows == 0) {
            return bind_literal(Value{expr.all});
        }
        const auto compare = [&](Value extreme) {
            auto bound = std::make_shared<Bound>();
            bound->kind = Bound::Kind::Compare;
            bound->type = DataType::Boolean;
            bound->op = expr.name;
            bound->nullable = true;
            bound->args = {left, bind_literal(std::move(extreme))};
            return bound;
        };
        const Bound::Kind joined = expr.all ? Bound::Kind::And : Bound::Kind::Or;
        BoundPtr test;
        if (expr.name == "=" || expr.name == "<>") {
            test = connective(joined, compare(std::move(row[2])), compare(std::move(row[3])));
        } else {
            const bool greater = expr.name == ">" || expr.name == ">=";
            // ANY needs the comparison to hold for the most favorable value, and ALL for the least favorable one.
            test = compare(std::move(row[(expr.all ? !greater : greater) ? 2 : 3]));
        }
        if (non_null == rows) {
            return test;
        }
        auto unknown = std::make_shared<Bound>();
        unknown->kind = Bound::Kind::Literal;
        unknown->type = DataType::Boolean;
        unknown->untyped_null = true;
        unknown->nullable = true;
        unknown->literal = Value::null(DataType::Boolean);
        return connective(joined, std::move(test), std::move(unknown));
    }

    // Scopes of the tables in a FROM clause, without planning them.
    Scope from_scope(const SelectCore& core) const {
        Scope scope;
        const auto add = [&](const TableRef& ref) {
            const Scope part = scope_of(table_info(ref).schema, ref.alias.empty() ? ref.name : ref.alias);
            scope.insert(scope.end(), part.begin(), part.end());
        };
        add(*core.from);
        for (const auto& join : core.joins) {
            add(join.table);
        }
        return scope;
    }

    // The tables of a FROM clause, scanned, with where each one's columns begin in their combined scope.
    struct FromTables {
        std::vector<Relation> sources;
        std::vector<std::size_t> begins;
        Scope combined;
        // Tables on the NULL-padded side of an outer join, which keep their WHERE conditions above the join.
        std::vector<bool> padded;

        std::size_t owner(std::size_t position) const {
            return static_cast<std::size_t>(std::upper_bound(begins.begin(), begins.end(), position) - begins.begin() - 1);
        }

        // The tables an expression's columns come from, with the usual error for a column that none of them has.
        std::set<std::size_t> tables_of(const Expr& expr) const {
            std::vector<const Expr*> columns;
            columns_in(expr, columns);
            std::set<std::size_t> tables;
            for (const auto* column : columns) {
                const auto found = resolve(*column, combined);
                if (!found) {
                    (void)bind_expression(*column, combined);
                    throw std::logic_error("unresolved column");
                }
                tables.insert(owner(*found));
            }
            return tables;
        }

        // The key an equality gives for joining table right onto the tables before it, as a position on each side.
        std::optional<std::pair<std::size_t, std::size_t>> join_key(const Expr& conjunct, std::size_t right) const {
            if (conjunct.kind != ExprKind::Binary || conjunct.name != "=") {
                return std::nullopt;
            }
            const Expr& left = without_plus(*conjunct.args[0]);
            const Expr& right_side = without_plus(*conjunct.args[1]);
            if (left.kind != ExprKind::Column || right_side.kind != ExprKind::Column) {
                return std::nullopt;
            }
            const auto a = resolve(left, combined);
            const auto b = resolve(right_side, combined);
            if (!a || !b) {
                return std::nullopt;
            }
            const std::size_t right_begin = begins[right];
            if (*a < right_begin && owner(*b) == right) {
                return std::pair{*a, *b - right_begin};
            }
            if (*b < right_begin && owner(*a) == right) {
                return std::pair{*b, *a - right_begin};
            }
            return std::nullopt;
        }
    };

    // The WHERE conditions that apply above the joins, once each table's own conditions filter its scan.
    struct PlacedWhere {
        std::vector<const Expr*> conditions;
        std::vector<const Expr*> subqueries;
        std::vector<const Expr*> rownums;
    };

    // How one join matches rows, the condition its errors point to, and for an inner join the rest of its ON.
    struct JoinKeys {
        MergeJoinMode mode = MergeJoinMode::Inner;
        std::vector<std::pair<std::size_t, std::size_t>> pairs;
        const Expr* anchor = nullptr;
        std::vector<const Expr*> residual;
    };

    // FROM, joins and WHERE, with an outer scope for a correlated EXISTS whose outer conditions were already removed.
    Relation from_where(const SelectCore& core, const std::vector<const Expr*>& where) const {
        FromTables from = from_tables(core);
        PlacedWhere placed = place_where(where, from);
        Relation result = std::move(from.sources[0]);
        for (std::size_t k = 0; k < core.joins.size(); k++) {
            result = join_next(std::move(result), core.joins[k], k, from, placed.conditions);
        }
        return finish_where(std::move(result), placed);
    }

    // Scans every table of FROM and marks the ones an outer join pads with NULLs.
    FromTables from_tables(const SelectCore& core) const {
        FromTables from;
        const auto add = [&](const TableRef& ref) {
            from.sources.push_back(scan(ref));
            from.begins.push_back(from.combined.size());
            from.combined.insert(from.combined.end(), from.sources.back().scope.begin(), from.sources.back().scope.end());
        };
        add(*core.from);
        for (const auto& join : core.joins) {
            add(join.table);
        }
        from.padded.assign(from.sources.size(), false);
        for (std::size_t k = 0; k < core.joins.size(); k++) {
            const JoinType type = core.joins[k].type;
            if (type == JoinType::Left || type == JoinType::Full) {
                from.padded[k + 1] = true;
            }
            if (type == JoinType::Right || type == JoinType::Full) {
                std::fill(from.padded.begin(), from.padded.begin() + static_cast<std::ptrdiff_t>(k + 1), true);
            }
        }
        return from;
    }

    // Sorts WHERE into ROWNUM bounds, IN and EXISTS that become joins, conditions on one table that filter its scan, and the rest.
    PlacedWhere place_where(const std::vector<const Expr*>& where, FromTables& from) const {
        PlacedWhere placed;
        std::vector<std::vector<BoundPtr>> pushed(from.sources.size());
        for (const auto* conjunct : where) {
            if (contains(*conjunct, is_rownum)) {
                placed.rownums.push_back(conjunct);
                continue;
            }
            // IN and its = ANY and <> ALL forms join only with a column on the left, and otherwise test a list of values.
            const bool joinable = conjunct->kind == ExprKind::Exists ||
                                  ((conjunct->kind == ExprKind::InQuery ||
                                    (conjunct->kind == ExprKind::Quantified &&
                                     ((conjunct->name == "=" && !conjunct->all) || (conjunct->name == "<>" && conjunct->all)))) &&
                                   without_plus(*conjunct->args[0]).kind == ExprKind::Column);
            if (joinable) {
                placed.subqueries.push_back(conjunct);
                continue;
            }
            if (contains(*conjunct, is_subquery)) {
                placed.conditions.push_back(conjunct);
                continue;
            }
            const auto tables = from.tables_of(*conjunct);
            if (tables.size() == 1 && !from.padded[*tables.begin()]) {
                const std::size_t t = *tables.begin();
                const Scope& scope = from.sources[t].scope;
                pushed[t].push_back(bind_expression(*conjunct, scope, subquery_hook(scope, {})));
                require_condition(*conjunct, *pushed[t].back());
            } else {
                placed.conditions.push_back(conjunct);
            }
        }
        for (std::size_t t = 0; t < from.sources.size(); t++) {
            if (!pushed[t].empty()) {
                from.sources[t].plan = filter(std::move(from.sources[t].plan), combine(pushed[t]));
            }
        }
        return placed;
    }

    // Joins table k + 1 of FROM onto the tables before it.
    Relation join_next(Relation left, const Join& join, std::size_t k, FromTables& from, std::vector<const Expr*>& conditions) const {
        Relation right = std::move(from.sources[k + 1]);
        const JoinKeys keys = join.type == JoinType::Comma ? comma_keys(join, k, from, conditions) : on_keys(join, k, from, left, right);
        Relation result = this->join(std::move(left), std::move(right), keys.mode, keys.pairs, *keys.anchor);
        // The rest of an inner ON filters right after its own join, so a later outer join still pads the rows it drops.
        if (!keys.residual.empty()) {
            std::vector<BoundPtr> residual;
            for (const auto* conjunct : keys.residual) {
                residual.push_back(bind_expression(*conjunct, result.scope));
                require_condition(*conjunct, *residual.back());
            }
            result.plan = filter(std::move(result.plan), combine(residual));
        }
        return result;
    }

    // Takes a comma join's equalities out of WHERE, keeping those that must still filter after a later outer join.
    static JoinKeys comma_keys(const Join& join, std::size_t k, const FromTables& from, std::vector<const Expr*>& conditions) {
        JoinKeys keys;
        for (auto it = conditions.begin(); it != conditions.end();) {
            if (auto key = from.join_key(**it, k + 1)) {
                keys.pairs.push_back(*key);
                keys.anchor = keys.anchor ? keys.anchor : *it;
                // A later outer join may pad these tables with NULLs, so the condition must still filter after every join.
                const auto tables = from.tables_of(**it);
                if (std::any_of(tables.begin(), tables.end(), [&](std::size_t t) { return from.padded[t]; })) {
                    ++it;
                } else {
                    it = conditions.erase(it);
                }
            } else {
                ++it;
            }
        }
        if (keys.pairs.empty()) {
            throw std::invalid_argument("joining " + join.table.name +
                                        " needs a condition such as a.id = b.id in WHERE, since cross joins are not supported");
        }
        return keys;
    }

    // Splits an ON clause into key equalities, filters on one side that run before the join, and for an inner join the rest.
    JoinKeys on_keys(const Join& join, std::size_t k, const FromTables& from, Relation& left, Relation& right) const {
        JoinKeys keys;
        keys.mode = join.type == JoinType::Inner ? MergeJoinMode::Inner
                  : join.type == JoinType::Left  ? MergeJoinMode::LeftOuter
                  : join.type == JoinType::Right ? MergeJoinMode::RightOuter
                                                 : MergeJoinMode::FullOuter;
        keys.anchor = join.on.get();
        std::vector<const Expr*> on;
        flatten(join.on.get(), on);
        std::vector<BoundPtr> left_filters;
        std::vector<BoundPtr> right_filters;
        const MergeJoinMode mode = keys.mode;
        for (const auto* conjunct : on) {
            if (contains(*conjunct, is_subquery) || contains(*conjunct, is_rownum)) {
                fail_at(*conjunct, "subqueries and ROWNUM are not supported in ON");
            }
            if (auto key = from.join_key(*conjunct, k + 1)) {
                keys.pairs.push_back(*key);
                continue;
            }
            const auto tables = from.tables_of(*conjunct);
            const bool right_only = tables.size() == 1 && *tables.begin() == k + 1;
            const bool left_only = !tables.empty() && *tables.rbegin() <= k;
            if (right_only && (mode == MergeJoinMode::Inner || mode == MergeJoinMode::LeftOuter)) {
                right_filters.push_back(bind_expression(*conjunct, right.scope));
                require_condition(*conjunct, *right_filters.back());
            } else if (left_only && (mode == MergeJoinMode::Inner || mode == MergeJoinMode::RightOuter)) {
                left_filters.push_back(bind_expression(*conjunct, left.scope));
                require_condition(*conjunct, *left_filters.back());
            } else if (mode == MergeJoinMode::Inner) {
                keys.residual.push_back(conjunct);
            } else {
                fail_at(*conjunct, "this ON condition is not supported for an outer join, which needs equalities between its two sides");
            }
        }
        if (!left_filters.empty()) {
            left.plan = filter(std::move(left.plan), combine(left_filters));
        }
        if (!right_filters.empty()) {
            right.plan = filter(std::move(right.plan), combine(right_filters));
        }
        if (keys.pairs.empty()) {
            fail_at(*join.on, "a join needs at least one equality between its two sides, such as a.id = b.id");
        }
        return keys;
    }

    // Applies what WHERE keeps above the joins: its remaining conditions, then IN and EXISTS as joins, then ROWNUM as a limit.
    Relation finish_where(Relation result, const PlacedWhere& placed) const {
        if (!placed.conditions.empty()) {
            std::vector<BoundPtr> conditions;
            for (const auto* conjunct : placed.conditions) {
                conditions.push_back(bind_expression(*conjunct, result.scope, subquery_hook(result.scope, {})));
                require_condition(*conjunct, *conditions.back());
            }
            result.plan = filter(std::move(result.plan), combine(conditions));
        }
        for (const auto* conjunct : placed.subqueries) {
            result = semi_join(std::move(result), *conjunct);
        }
        if (!placed.rownums.empty()) {
            std::optional<std::uint64_t> limit;
            for (const auto* conjunct : placed.rownums) {
                const std::uint64_t bound = rownum_limit(*conjunct);
                limit = limit ? std::min(*limit, bound) : bound;
            }
            result.plan = std::make_unique<LimitPlan>(std::move(result.plan), limit);
        }
        return result;
    }

    static void require_condition(const Expr& at, const Bound& bound) {
        if (!bound.untyped_null && bound.type != DataType::Boolean) {
            fail_at(at, "expected a condition, not a " + sql_type_name(bound.type) + " value");
        }
    }

    // ROWNUM <= n, ROWNUM < n and ROWNUM = 1 stop after that many rows, as Oracle numbers rows before sorting.
    static std::uint64_t rownum_limit(const Expr& conjunct) {
        const bool shape = conjunct.kind == ExprKind::Binary && without_plus(*conjunct.args[0]).kind == ExprKind::Rownum &&
                           conjunct.args[1]->kind == ExprKind::Literal &&
                           std::holds_alternative<std::int64_t>(conjunct.args[1]->literal);
        if (!shape) {
            fail_at(conjunct, "ROWNUM is supported as ROWNUM <= n, ROWNUM < n or ROWNUM = n in WHERE");
        }
        const std::int64_t n = std::get<std::int64_t>(conjunct.args[1]->literal);
        if (conjunct.name == "<=") {
            return static_cast<std::uint64_t>(std::max<std::int64_t>(n, 0));
        }
        if (conjunct.name == "<") {
            return n <= 1 ? 0 : static_cast<std::uint64_t>(n - 1);
        }
        if (conjunct.name == "=") {
            return n == 1 ? 1 : 0;
        }
        fail_at(conjunct, "ROWNUM is supported as ROWNUM <= n, ROWNUM < n or ROWNUM = n in WHERE");
    }

    // IN, NOT IN, EXISTS and NOT EXISTS joined by AND become semi and anti joins on equality keys.
    Relation semi_join(Relation outer, const Expr& conjunct) const {
        if (conjunct.kind == ExprKind::Exists) {
            return exists(std::move(outer), conjunct);
        }
        const bool negated = conjunct.kind == ExprKind::Quantified ? conjunct.all : conjunct.negated;
        const Expr& left = without_plus(*conjunct.args[0]);
        if (left.kind != ExprKind::Column) {
            fail_at(left, "IN with a subquery needs a column on its left");
        }
        const auto position = resolve(left, outer.scope);
        if (!position) {
            (void)bind_expression(left, outer.scope);
            throw std::logic_error("unresolved column");
        }
        if (correlated(*conjunct.query, outer.scope)) {
            fail_at(conjunct, "IN with a subquery that refers to the outer query is not supported, so write it as EXISTS");
        }
        Relation inner = subquery_relation(conjunct, *conjunct.query);
        // The key types are checked first, so a mismatch is reported even when an empty subquery decides NOT IN alone.
        // A column of bare NULLs takes the left side's type instead.
        if (untyped_null(inner, 0)) {
            inner = widen(std::move(inner), {outer.scope[*position].type});
        } else {
            check_join_key(outer.scope[*position], inner.scope[0], conjunct);
        }
        if (negated) {
            // NOT IN over a subquery without rows is TRUE for every row, NULLs included.
            Relation probe = subquery_relation(conjunct, *conjunct.query);
            if (context_.run(LimitPlan{std::move(probe.plan), 1}, 1).empty()) {
                return outer;
            }
            // Otherwise NOT IN is never TRUE for a NULL on the left, and never TRUE at all once the subquery holds a NULL.
            outer.plan = filter(std::move(outer.plan), bind_is_not_null(*position, outer.scope[*position]));
            if (inner.scope[0].nullable) {
                Relation check = subquery_relation(conjunct, *conjunct.query);
                auto nulls = filter(std::move(check.plan), bind_is_null(0, check.scope[0]));
                if (!context_.run(*nulls, 1).empty()) {
                    outer.plan = filter(std::move(outer.plan), bind_literal(Value{false}));
                    return outer;
                }
            }
        }
        return join(std::move(outer), std::move(inner), negated ? MergeJoinMode::LeftAnti : MergeJoinMode::LeftSemi,
                    {{*position, 0}}, conjunct);
    }

    static BoundPtr bind_is_null(std::size_t index, const ScopeColumn& column) {
        auto test = std::make_shared<Bound>();
        test->kind = Bound::Kind::IsNull;
        test->type = DataType::Boolean;
        test->args.push_back(column_ref(index, column));
        return test;
    }

    static BoundPtr bind_is_not_null(std::size_t index, const ScopeColumn& column) {
        auto test = std::const_pointer_cast<Bound>(bind_is_null(index, column));
        test->negated = true;
        return test;
    }

    Relation exists(Relation outer, const Expr& conjunct) const {
        const Query& query = *conjunct.query;
        // An uncorrelated subquery is planned in full and run once, so every clause it has counts.
        if (!correlated(query, outer.scope)) {
            Relation inner = Planner{context_}.query(query);
            const bool found = !context_.run(LimitPlan{std::move(inner.plan), 1}, 1).empty();
            if (found == conjunct.negated) {
                outer.plan = filter(std::move(outer.plan), bind_literal(Value{false}));
            }
            return outer;
        }
        if (query.cores.size() != 1 || !query.cores[0].from) {
            fail_at(conjunct, "a correlated EXISTS supports a single SELECT with FROM");
        }
        const SelectCore& inner_core = query.cores[0];
        bool aggregated = !inner_core.group_by.empty() || inner_core.having != nullptr;
        for (const auto& item : inner_core.items) {
            aggregated = aggregated || (item.expr && has_aggregate(*item.expr));
        }
        if (aggregated || query.limit || query.offset) {
            fail_at(conjunct, "a correlated EXISTS cannot use GROUP BY, HAVING, aggregates, LIMIT or OFFSET");
        }
        const Scope inner_scope = from_scope(inner_core);
        std::vector<const Expr*> where;
        flatten(inner_core.where.get(), where);
        std::vector<const Expr*> inner_where;
        std::vector<std::pair<std::size_t, std::size_t>> keys;
        for (const auto* part : where) {
            std::vector<const Expr*> columns;
            columns_in(*part, columns);
            const bool correlated = std::any_of(columns.begin(), columns.end(), [&](const Expr* column) {
                return !resolve(*column, inner_scope) && resolve(*column, outer.scope);
            });
            if (!correlated) {
                inner_where.push_back(part);
                continue;
            }
            const bool equality = part->kind == ExprKind::Binary && part->name == "=" &&
                                  without_plus(*part->args[0]).kind == ExprKind::Column &&
                                  without_plus(*part->args[1]).kind == ExprKind::Column;
            if (!equality) {
                fail_at(*part, "a correlated EXISTS condition must be an equality between an inner and an outer column");
            }
            const Expr& a = without_plus(*part->args[0]);
            const Expr& b = without_plus(*part->args[1]);
            const auto a_inner = resolve(a, inner_scope);
            const auto b_inner = resolve(b, inner_scope);
            if (a_inner && !b_inner) {
                keys.emplace_back(*resolve(b, outer.scope), *a_inner);
            } else if (b_inner && !a_inner) {
                keys.emplace_back(*resolve(a, outer.scope), *b_inner);
            } else {
                fail_at(*part, "a correlated EXISTS condition must compare an inner column with an outer one");
            }
        }
        if (keys.empty()) {
            fail_at(conjunct, "a correlated EXISTS needs an equality between an inner and an outer column");
        }
        Relation inner = from_where(inner_core, inner_where);
        return join(std::move(outer), std::move(inner), conjunct.negated ? MergeJoinMode::LeftAnti : MergeJoinMode::LeftSemi,
                    keys, conjunct);
    }

    Relation constant_row() const {
        Relation relation;
        relation.plan = std::make_unique<ScanPlan>(Schema{std::vector<Column>{}}, std::vector<Row>{Row{std::vector<Value>{}}});
        return relation;
    }

    struct Grouped {
        Relation relation;
        BindHook hook;
        std::shared_ptr<const Scope> input;
    };

    // Collects aggregate calls once each, keeping each call's identity once so that many calls plan in linear time.
    // The left side of IN, ANY, or ALL belongs to this query and is searched, while a subquery's own clauses are planned on their own.
    static void collect(const Expr& expr, const ColumnPosition& position, std::vector<const Expr*>& calls, std::unordered_set<std::string>& seen,
                        bool inside) {
        if (expr.kind == ExprKind::Function && is_aggregate_name(expr.name)) {
            if (inside) {
                fail_at(expr, "aggregates cannot be nested");
            }
            if (seen.insert(identity(expr, position)).second) {
                calls.push_back(&expr);
            }
            for (const auto& arg : expr.args) {
                collect(*arg, position, calls, seen, true);
            }
            return;
        }
        for (const auto& arg : expr.args) {
            if (arg) {
                collect(*arg, position, calls, seen, inside);
            }
        }
    }

    // The select item a GROUP BY number names by position, which must exist and must not hold an aggregate.
    static const Expr* item_at(const Expr& key, const SelectCore& core) {
        const auto position = std::get<std::int64_t>(key.literal);
        if (position < 1 || static_cast<std::size_t>(position) > core.items.size()) {
            fail_at(key, "GROUP BY position " + std::to_string(position) + " is out of range");
        }
        const Expr& item = *core.items[static_cast<std::size_t>(position - 1)].expr;
        if (has_aggregate(item)) {
            fail_at(key, "GROUP BY position " + std::to_string(position) + " names an aggregate");
        }
        return &item;
    }

    // A select alias in HAVING gets a message saying to repeat its expression, unless an input column has that name.
    static void reject_having_aliases(const Expr& expr, const SelectCore& core, const Scope& input) {
        if (expr.kind == ExprKind::Column && expr.table.empty() && !resolves(expr, input)) {
            for (const auto& item : core.items) {
                if (lower_case(item.alias) == lower_case(expr.name)) {
                    fail_at(expr, "HAVING cannot use the select alias '" + expr.name + "', so repeat its expression");
                }
            }
        }
        for (const auto& arg : expr.args) {
            if (arg) {
                reject_having_aliases(*arg, core, input);
            }
        }
    }

    // The columns that grouping reads, computed from its input, and the aggregates over them.
    // An aggregate other than COUNT over an untyped argument is always NULL, so it is marked in untyped_aggregates and fits any type.
    struct GroupingInput {
        std::vector<BoundPtr> expressions;
        std::vector<Column> columns;
        std::vector<Aggregate> aggregates;
        std::vector<bool> untyped_aggregates;
        bool distinct = false;
        bool mixed = false;
    };

    Grouped group(const SelectCore& core, Relation input, const std::vector<OrderItem>* order) const {
        auto shared_scope = std::make_shared<Scope>(input.scope);
        const ColumnPosition position = position_in(shared_scope);
        const std::vector<const Expr*> calls = aggregate_calls(core, input.scope, position, order);
        const BindHook plain = subquery_hook(*shared_scope, {});
        const std::vector<const Expr*> group_by = resolve_group_by(core, *shared_scope);
        const GroupingInput grouping = grouping_input(group_by, calls, *shared_scope, plain, position);

        Grouped grouped;
        grouped.relation.plan = grouping_plan(std::move(input.plan), grouping, group_by.size());
        const Schema& schema = grouped.relation.plan->schema();
        for (std::size_t i = 0; i < schema.column_count(); i++) {
            grouped.relation.scope.push_back(ScopeColumn{"", schema.column(i).name, schema.column(i).type,
                                                         schema.column(i).nullable});
            grouped.relation.untyped_nulls.push_back(i < group_by.size() ? grouping.expressions[i]->untyped_null
                                                                          : grouping.untyped_aggregates[i - group_by.size()]);
        }
        auto post_scope = std::make_shared<Scope>(grouped.relation.scope);
        grouped.hook = grouped_hook(shared_scope, post_scope, grouped.relation.untyped_nulls, position, calls, group_by);
        if (core.having) {
            BoundPtr condition = bind_expression(*core.having, *post_scope, subquery_hook(*post_scope, grouped.hook));
            require_condition(*core.having, *condition);
            grouped.relation.plan = filter(std::move(grouped.relation.plan), condition);
        }
        grouped.input = shared_scope;
        return grouped;
    }

    // The aggregate calls of the select list, HAVING, and ORDER BY, each once, in the order they first appear.
    static std::vector<const Expr*> aggregate_calls(const SelectCore& core, const Scope& input, const ColumnPosition& position,
                                                    const std::vector<OrderItem>* order) {
        std::vector<const Expr*> calls;
        std::unordered_set<std::string> seen;
        for (const auto& item : core.items) {
            if (item.star) {
                throw std::invalid_argument("SELECT * cannot be combined with GROUP BY or aggregates");
            }
            collect(*item.expr, position, calls, seen, false);
        }
        if (core.having) {
            // Aliases are checked before anything binds, so an aggregate's argument in HAVING gets this message too.
            reject_having_aliases(*core.having, core, input);
            collect(*core.having, position, calls, seen, false);
        }
        if (order) {
            for (const auto& item : *order) {
                collect(*item.expr, position, calls, seen, false);
            }
        }
        return calls;
    }

    // A GROUP BY number is a select item's position, and a name that is no input column but a select alias is the first item with it, as in SQLite.
    static std::vector<const Expr*> resolve_group_by(const SelectCore& core, const Scope& input) {
        std::vector<const Expr*> group_by;
        for (const auto& key : core.group_by) {
            const Expr* chosen = key.get();
            if (key->kind == ExprKind::Literal && std::holds_alternative<std::int64_t>(key->literal)) {
                chosen = item_at(*key, core);
            } else if (const Expr& named = without_plus(*key); named.kind == ExprKind::Column && named.table.empty() && !resolves(named, input)) {
                for (const auto& item : core.items) {
                    if (item.expr && lower_case(item.alias) == lower_case(named.name)) {
                        chosen = item.expr.get();
                        break;
                    }
                }
            }
            group_by.push_back(chosen);
        }
        return group_by;
    }

    // Binds the group keys, then the one DISTINCT argument, then each other aggregate's argument, as columns computed from the input.
    static GroupingInput grouping_input(const std::vector<const Expr*>& group_by, const std::vector<const Expr*>& calls,
                                        const Scope& input, const BindHook& plain, const ColumnPosition& position) {
        GroupingInput grouping;
        auto& expressions = grouping.expressions;
        auto& columns = grouping.columns;
        for (const auto* key : group_by) {
            if (has_aggregate(*key)) {
                fail_at(*key, "GROUP BY cannot hold an aggregate");
            }
            expressions.push_back(bind_expression(*key, input, plain));
            columns.emplace_back("g" + std::to_string(columns.size()), expressions.back()->type,
                                 expressions.back()->nullable);
        }
        const std::size_t groups = group_by.size();
        const auto first_distinct = std::find_if(calls.begin(), calls.end(), [](const Expr* call) { return call->distinct; });
        grouping.distinct = first_distinct != calls.end();
        grouping.mixed = grouping.distinct && std::any_of(calls.begin(), calls.end(), [](const Expr* call) { return !call->distinct; });
        // An untyped argument is read as an INTEGER NULL, so SUM and AVG take it, as in SQLite.
        std::vector<bool> untyped(groups, false);
        const auto append_argument = [&](const Expr& argument) {
            const std::size_t column = columns.size();
            expressions.push_back(bind_expression(argument, input, plain));
            const Bound& bound = *expressions.back();
            untyped.push_back(bound.untyped_null);
            columns.emplace_back("v" + std::to_string(column), bound.untyped_null ? DataType::Int64 : bound.type, bound.nullable || bound.untyped_null);
            return column;
        };
        std::string distinct_argument;
        if (grouping.distinct) {
            const Expr& call = **first_distinct;
            if (call.args.size() != 1) {
                fail_at(call, call.name + " takes one argument");
            }
            distinct_argument = identity(*call.args[0], position);
            append_argument(*call.args[0]);
        }
        auto& aggregates = grouping.aggregates;
        const Expr* different = nullptr;
        for (const auto* call : calls) {
            if (call->star) {
                if (call->name != "COUNT") {
                    fail_at(*call, call->name + "(*) is not supported, only COUNT(*)");
                }
                aggregates.push_back(Aggregate::count_rows("a" + std::to_string(aggregates.size())));
                grouping.untyped_aggregates.push_back(false);
                continue;
            }
            if (call->args.size() != 1) {
                fail_at(*call, call->name + " takes one argument");
            }
            // A different DISTINCT argument is reported only after every argument binds, so an ambiguous name reports itself in any order.
            if (call->distinct && identity(*call->args[0], position) != distinct_argument) {
                (void)bind_expression(*call->args[0], input, plain);
                different = different ? different : call;
                continue;
            }
            const std::size_t column = call->distinct ? groups : append_argument(*call->args[0]);
            const DataType type = columns[column].type;
            if ((call->name == "SUM" || call->name == "AVG") && !numeric(type)) {
                fail_at(*call, call->name + " needs numbers, not " + sql_type_name(type));
            }
            const std::string name = "a" + std::to_string(aggregates.size());
            aggregates.push_back(call->name == "COUNT" ? Aggregate::count(column, name)
                               : call->name == "SUM"   ? Aggregate::sum(column, name)
                               : call->name == "MIN"   ? Aggregate::min(column, name)
                               : call->name == "MAX"   ? Aggregate::max(column, name)
                                                       : Aggregate::average(column, name));
            grouping.untyped_aggregates.push_back(call->name != "COUNT" && untyped[column]);
        }
        if (different) {
            fail_at(*different, "DISTINCT aggregates must use the same expression");
        }
        return grouping;
    }

    // Groups inside Sort when every aggregate is plain, and in a stream after DISTINCT arguments are removed otherwise.
    std::unique_ptr<Plan> grouping_plan(std::unique_ptr<Plan> plan, const GroupingInput& grouping, std::size_t groups) const {
        if (!grouping.columns.empty()) {
            plan = std::make_unique<ComputePlan>(std::move(plan), Schema{grouping.columns}, grouping.expressions);
        }
        SortKey key;
        for (std::size_t i = 0; i < groups; i++) {
            key.emplace_back(i);
        }
        if (grouping.distinct) {
            SortKey all = key;
            all.emplace_back(groups);
            if (grouping.mixed) {
                plan = witnessed_sort(std::move(plan), context_.options, all);
                plan = std::make_unique<DistinctArgumentPlan>(std::move(plan), groups);
            } else {
                plan = witnessed_in_sort(std::move(plan), context_.options, all, Grouping::distinct());
            }
        }
        if (groups > 0) {
            plan = grouping.distinct ? witnessed_in_stream(std::move(plan), context_.options, key, Grouping::aggregate(grouping.aggregates))
                                     : witnessed_in_sort(std::move(plan), context_.options, key, Grouping::aggregate(grouping.aggregates));
        } else {
            plan = std::make_unique<GlobalAggregatePlan>(std::move(plan), grouping.aggregates);
        }
        return plan;
    }

    // Binds an expression over the grouped rows: an aggregate call or a group key becomes its output column, and any other column is an error.
    static BindHook grouped_hook(std::shared_ptr<const Scope> shared_scope, std::shared_ptr<const Scope> post_scope, std::vector<bool> untyped,
                                 const ColumnPosition& position, const std::vector<const Expr*>& calls, const std::vector<const Expr*>& group_by) {
        const std::size_t groups = group_by.size();
        std::vector<std::string> call_keys;
        for (const auto* call : calls) {
            call_keys.push_back(identity(*call, position));
        }
        std::vector<std::string> group_keys;
        std::vector<ExprKind> key_kinds;
        for (const auto* group_key : group_by) {
            group_keys.push_back(identity(*group_key, position));
            key_kinds.push_back(without_plus(*group_key).kind);
        }
        return [shared_scope, post_scope, untyped, position, call_keys, group_keys, key_kinds, groups](const Expr& expr) -> BoundPtr {
            // Only an aggregate call or a node of a kind some group key has can match, so no other node pays to encode the columns below it.
            const bool aggregate = expr.kind == ExprKind::Function && is_aggregate_name(expr.name);
            if (aggregate || std::find(key_kinds.begin(), key_kinds.end(), expr.kind) != key_kinds.end()) {
                const std::string key = identity(expr, position);
                for (std::size_t i = 0; aggregate && i < call_keys.size(); i++) {
                    if (call_keys[i] == key) {
                        return column_ref(groups + i, (*post_scope)[groups + i], untyped[groups + i]);
                    }
                }
                for (std::size_t i = 0; i < group_keys.size(); i++) {
                    if (group_keys[i] == key) {
                        return column_ref(i, (*post_scope)[i], untyped[i]);
                    }
                }
            }
            if (expr.kind == ExprKind::Column) {
                // A name that is no input column gets the usual unknown-column error, from binding it against the input.
                if (!resolve(expr, *shared_scope)) {
                    (void)bind_expression(expr, *shared_scope);
                }
                fail_at(expr, "column '" + expr.name + "' must appear in GROUP BY or inside an aggregate");
            }
            return nullptr;
        };
    }

    // The select list's columns: their bound expressions, the expressions they came from, and whether ORDER BY can name them.
    // Only a column named by an alias, by *, or by table.* can be named in ORDER BY, as in SQLite, and another is found by its expression.
    struct SelectList {
        std::vector<BoundPtr> expressions;
        std::vector<Column> columns;
        std::vector<const Expr*> sources;
        std::vector<bool> named;
    };

    Relation plan_core(const SelectCore& core, const std::vector<OrderItem>* order) const {
        Relation input = core_input(core);
        BindHook hook;
        // ORDER BY +g needs the columns before grouping, to tell an input column g from an alias g.
        std::shared_ptr<const Scope> from;
        if (aggregates(core, order)) {
            Grouped grouped = group(core, std::move(input), order);
            input = std::move(grouped.relation);
            hook = std::move(grouped.hook);
            from = std::move(grouped.input);
        }
        auto scope = std::make_shared<Scope>(input.scope);
        if (!from) {
            from = scope;
        }
        const BindHook full = subquery_hook(*scope, hook);
        SelectList list = select_list(core, *scope, full);
        const std::size_t visible = list.columns.size();
        const SortKey key = order ? order_keys(*order, core, from, *scope, full, list) : SortKey{};
        return finish_core(std::move(input.plan), std::move(list), visible, key, core.distinct);
    }

    // FROM and WHERE, or without FROM a single row with no columns.
    Relation core_input(const SelectCore& core) const {
        if (core.from) {
            std::vector<const Expr*> where;
            flatten(core.where.get(), where);
            return from_where(core, where);
        }
        if (core.where || !core.group_by.empty() || core.having) {
            throw std::invalid_argument("WHERE, GROUP BY and HAVING need a FROM clause");
        }
        return constant_row();
    }

    // Whether the query groups: it has GROUP BY or HAVING, or an aggregate in its select list or ORDER BY.
    static bool aggregates(const SelectCore& core, const std::vector<OrderItem>* order) {
        bool aggregated = !core.group_by.empty() || core.having != nullptr;
        for (const auto& item : core.items) {
            aggregated = aggregated || (item.expr && has_aggregate(*item.expr));
        }
        if (order && !aggregated) {
            for (const auto& item : *order) {
                aggregated = aggregated || has_aggregate(*item.expr);
            }
        }
        return aggregated;
    }

    // Binds each select item, expanding * and table.* into the columns they stand for.
    static SelectList select_list(const SelectCore& core, const Scope& scope, const BindHook& full) {
        SelectList list;
        for (const auto& item : core.items) {
            if (item.star) {
                if (!core.from) {
                    throw std::invalid_argument("SELECT * needs a FROM clause");
                }
                bool any = false;
                for (std::size_t i = 0; i < scope.size(); i++) {
                    if (!item.star_table.empty() && lower_case(scope[i].table) != lower_case(item.star_table)) {
                        continue;
                    }
                    any = true;
                    list.expressions.push_back(column_ref(i, scope[i]));
                    list.columns.emplace_back(scope[i].name, scope[i].type, scope[i].nullable);
                    list.sources.push_back(nullptr);
                    list.named.push_back(true);
                }
                if (!any) {
                    throw std::invalid_argument("no table named '" + item.star_table + "' for " + item.star_table + ".*");
                }
                continue;
            }
            list.expressions.push_back(bind_expression(*item.expr, scope, full));
            const auto& bound = *list.expressions.back();
            list.columns.emplace_back(output_name(item), bound.type, bound.nullable || bound.untyped_null);
            list.sources.push_back(item.expr.get());
            list.named.push_back(!item.alias.empty());
        }
        return list;
    }

    // The sort key for ORDER BY, where an item that is no visible column becomes a hidden column after them.
    static SortKey order_keys(const std::vector<OrderItem>& order, const SelectCore& core, const std::shared_ptr<const Scope>& from,
                              const Scope& scope, const BindHook& full, SelectList& list) {
        const std::size_t visible = list.columns.size();
        const ColumnPosition position = position_in(from);
        std::vector<std::optional<std::string>> source_keys(visible);
        SortKey key;
        for (const auto& item : order) {
            // ORDER BY +g reads an input column g if there is one, and otherwise names the alias g, as in SQLite.
            const Expr& inner = without_plus(*item.expr);
            const bool alias = &inner != item.expr.get() && inner.kind == ExprKind::Column && inner.table.empty() && !resolves(inner, *from);
            // Only the visible columns can be named, so a hidden sort key never captures a later item.
            std::optional<std::size_t> index =
                output_position(alias ? inner : *item.expr, std::span<const Column>{list.columns.data(), visible}, list.named, list.sources);
            if (!index && has_subquery(*item.expr)) {
                index = subquery_position(*item.expr, position, list.sources, source_keys);
            }
            if (!index) {
                // Binding comes first, so an ambiguous or unknown name reports itself even under DISTINCT.
                BoundPtr bound = bind_expression(*item.expr, scope, full);
                index = bound_position(*item.expr, *bound, std::span<const BoundPtr>{list.expressions.data(), visible}, list.sources);
                if (!index) {
                    if (core.distinct) {
                        fail_at(*item.expr, "with SELECT DISTINCT, ORDER BY must name a selected column");
                    }
                    list.expressions.push_back(std::move(bound));
                    list.columns.emplace_back("(sort key " + std::to_string(list.columns.size() - visible + 1) + ")",
                                              list.expressions.back()->type, true);
                    index = list.columns.size() - 1;
                }
            }
            key.push_back(order_column(*index, item));
        }
        return key;
    }

    // Computes the select list, removes duplicates for DISTINCT, sorts, and drops the hidden sort columns.
    Relation finish_core(std::unique_ptr<Plan> input, SelectList list, std::size_t visible, const SortKey& key, bool distinct) const {
        std::vector<Column>& columns = list.columns;
        Relation result;
        result.plan = std::make_unique<ComputePlan>(std::move(input), Schema{columns}, list.expressions);
        if (distinct) {
            result.plan = witnessed_in_sort(std::move(result.plan), context_.options, every_column(columns.size()),
                                            Grouping::distinct());
        }
        if (!key.empty()) {
            result.plan = witnessed_sort(std::move(result.plan), context_.options, key);
        }
        if (columns.size() > visible) {
            std::vector<std::size_t> kept(visible);
            for (std::size_t i = 0; i < visible; i++) {
                kept[i] = i;
            }
            result.plan = std::make_unique<ProjectPlan>(std::move(result.plan), kept);
            columns.erase(columns.begin() + static_cast<std::ptrdiff_t>(visible), columns.end());
        }
        for (std::size_t i = 0; i < columns.size(); i++) {
            result.scope.push_back(ScopeColumn{"", columns[i].name, columns[i].type, columns[i].nullable});
            result.untyped_nulls.push_back(list.expressions[i]->untyped_null);
        }
        return result;
    }

    // NULL is the smallest value, as in SQLite, so it comes first ascending and last descending unless NULLS FIRST or LAST says otherwise.
    static KeyColumn order_column(std::size_t index, const OrderItem& item) {
        const bool nulls_first = item.nulls_first.value_or(!item.descending);
        return KeyColumn{index, item.descending ? SortDirection::Descending : SortDirection::Ascending,
                         nulls_first ? NullOrder::First : NullOrder::Last};
    }

    // An ORDER BY item names a visible column by position, by a name the column was given, or by repeating its expression exactly.
    // Only columns marked named count by name, so a select item without an alias never hides a later alias, as in SQLite.
    static std::optional<std::size_t> output_position(const Expr& expr, std::span<const Column> visible, const std::vector<bool>& named,
                                                      const std::vector<const Expr*>& sources) {
        if (expr.kind == ExprKind::Literal && std::holds_alternative<std::int64_t>(expr.literal)) {
            const auto position = std::get<std::int64_t>(expr.literal);
            if (position < 1 || static_cast<std::size_t>(position) > visible.size()) {
                fail_at(expr, "ORDER BY position " + std::to_string(position) + " is out of range");
            }
            return static_cast<std::size_t>(position - 1);
        }
        if (expr.kind == ExprKind::Column && expr.table.empty()) {
            const std::string name = lower_case(expr.name);
            for (std::size_t i = 0; i < visible.size(); i++) {
                if (named[i] && lower_case(visible[i].name) == name) {
                    return i;
                }
            }
        }
        const std::string key = identity(expr);
        for (std::size_t i = 0; i < sources.size(); i++) {
            if (sources[i] && identity(*sources[i]) == key) {
                return i;
            }
        }
        return std::nullopt;
    }

    // The visible column whose expression holding a subquery matches the item's identity in the input, found before binding runs it.
    // That identity resolves the columns outside the subquery, so k and h.k match, and keeps the subquery's text.
    // Each visible column's identity is encoded once, and stays empty when it holds no subquery.
    static std::optional<std::size_t> subquery_position(const Expr& item, const ColumnPosition& position, const std::vector<const Expr*>& sources,
                                                        std::vector<std::optional<std::string>>& source_keys) {
        const std::string key = identity(item, position);
        for (std::size_t i = 0; i < source_keys.size(); i++) {
            if (!source_keys[i]) {
                source_keys[i] = sources[i] && has_subquery(*sources[i]) ? identity(*sources[i], position) : std::string{};
            }
            if (*source_keys[i] == key) {
                return i;
            }
        }
        return std::nullopt;
    }

    // The visible column whose bound expression matches the item's, however each was spelled.
    // Binding replaces a subquery with its current value, so an expression holding one is matched only by subquery_position.
    static std::optional<std::size_t> bound_position(const Expr& item, const Bound& bound, std::span<const BoundPtr> visible,
                                                     const std::vector<const Expr*>& sources) {
        if (has_subquery(item)) {
            return std::nullopt;
        }
        for (std::size_t i = 0; i < visible.size(); i++) {
            if ((sources[i] == nullptr || !has_subquery(*sources[i])) && same_bound(*visible[i], bound)) {
                return i;
            }
        }
        return std::nullopt;
    }

    Relation widen(Relation relation, const std::vector<DataType>& types) const {
        bool needed = false;
        std::vector<BoundPtr> expressions;
        std::vector<Column> columns;
        // A one-argument COALESCE converts its value to the wider type.
        for (std::size_t i = 0; i < relation.scope.size(); i++) {
            const auto column = relation.scope[i];
            if (column.type != types[i]) {
                needed = true;
                auto wrapper = std::make_shared<Bound>();
                wrapper->kind = Bound::Kind::Function;
                wrapper->op = "COALESCE";
                wrapper->type = types[i];
                wrapper->nullable = column.nullable;
                wrapper->args.push_back(column_ref(i, column));
                expressions.push_back(wrapper);
            } else {
                expressions.push_back(column_ref(i, column));
            }
            columns.emplace_back(column.name, types[i], column.nullable);
            relation.scope[i].type = types[i];
        }
        if (needed) {
            relation.plan = std::make_unique<ComputePlan>(std::move(relation.plan), Schema{columns}, expressions);
        }
        return relation;
    }

    Relation set_operation(Relation left, Relation right, SetOp op) const {
        if (left.scope.size() != right.scope.size()) {
            throw std::invalid_argument("each SELECT in a set operation must return the same number of columns (" +
                                        std::to_string(left.scope.size()) + " and " + std::to_string(right.scope.size()) + ")");
        }
        std::vector<DataType> types;
        std::vector<bool> untyped;
        for (std::size_t i = 0; i < left.scope.size(); i++) {
            const DataType a = left.scope[i].type;
            const DataType b = right.scope[i].type;
            // A column of bare NULLs takes the other side's type, and stays untyped only when both sides are.
            untyped.push_back(untyped_null(left, i) && untyped_null(right, i));
            if (untyped_null(left, i) || untyped_null(right, i)) {
                types.push_back(untyped_null(left, i) ? b : a);
            } else if (a == b) {
                types.push_back(a);
            } else if (numeric(a) && numeric(b)) {
                types.push_back(DataType::Double);
            } else {
                throw std::invalid_argument("set operation column " + std::to_string(i + 1) + " mixes " + sql_type_name(a) +
                                            " and " + sql_type_name(b));
            }
        }
        left = widen(std::move(left), types);
        right = widen(std::move(right), types);
        Relation result;
        result.scope = left.scope;
        if (op == SetOp::UnionAll) {
            std::vector<std::unique_ptr<Plan>> children;
            children.push_back(std::move(left.plan));
            children.push_back(std::move(right.plan));
            result.plan = std::make_unique<ConcatPlan>(std::move(children));
        } else {
            const SortKey key = every_column(types.size());
            const MergeJoinMode mode = op == SetOp::Union ? MergeJoinMode::Union
                                     : op == SetOp::Intersect ? MergeJoinMode::Intersect
                                                              : MergeJoinMode::Except;
            result.plan = witnessed_join(witnessed_sort(std::move(left.plan), context_.options, key),
                                         witnessed_sort(std::move(right.plan), context_.options, key), key, key, mode,
                                         context_.options);
        }
        refresh(result);
        result.untyped_nulls = std::move(untyped);
        return result;
    }

    Relation order_compound(Relation relation, const std::vector<OrderItem>& order) const {
        std::vector<Column> columns;
        for (const auto& column : relation.scope) {
            columns.emplace_back(column.name, column.type, column.nullable);
        }
        SortKey key;
        // After a set operation every output name counts, including one a column got from its own spelling.
        const std::vector<bool> named(columns.size(), true);
        const std::vector<const Expr*> sources(columns.size(), nullptr);
        for (const auto& item : order) {
            const auto index = output_position(*item.expr, columns, named, sources);
            if (!index) {
                fail_at(*item.expr, "ORDER BY after a set operation must name an output column or position");
            }
            key.push_back(order_column(*index, item));
        }
        relation.plan = witnessed_sort(std::move(relation.plan), context_.options, key);
        return relation;
    }

    const PlannerContext& context_;
};

}

PlannedQuery plan_query(const Query& query, const PlannerContext& context) {
    Planner planner{context};
    Relation relation = planner.query(query);
    return PlannedQuery{std::move(relation.plan), query.into};
}

InsertSource plan_insert_source(const Query& query, const PlannerContext& context) {
    Planner planner{context};
    Relation relation = planner.query(query);
    relation.untyped_nulls.resize(relation.scope.size());
    return InsertSource{std::move(relation.plan), std::move(relation.untyped_nulls)};
}

BoundPtr bind_with_subqueries(const Expr& expr, const Scope& scope, const PlannerContext& context) {
    return Planner{context}.bind_now(expr, scope);
}

RowPredicate predicate_of(BoundPtr condition) {
    // Strings a condition makes while it decides one row are freed before it returns, so they are counted apart from the query's budget.
    auto scratch = std::make_shared<MemoryBudget>(std::numeric_limits<std::size_t>::max() / 4);
    return [condition = std::move(condition), scratch](const Row& row) {
        EvalContext context{*scratch, 0};
        return is_true(evaluate(*condition, row, context));
    };
}

}
