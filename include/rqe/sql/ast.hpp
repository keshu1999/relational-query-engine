#ifndef RQE_SQL_AST_HPP
#define RQE_SQL_AST_HPP

#include "rqe/data/data_type.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace rqe::sql {

struct Query;
struct Expr;
using ExprPtr = std::unique_ptr<Expr>;

// A literal as written: NULL, an integer, a decimal, a string or a boolean.
using Literal = std::variant<std::monostate, std::int64_t, double, std::string, bool>;

enum class ExprKind {
    Literal,
    Column,
    Unary,
    Binary,
    Function,
    IsNull,
    Between,
    InList,
    InQuery,
    Exists,
    Like,
    Case,
    Quantified,
    Subquery,
    Rownum
};

// One node of an expression tree, with the line and column where it starts.
// Unary and Binary keep their operator in name, Column its qualifier in table and its name in name, and Function its upper-case name.
// Case holds its operand or nullptr, then each WHEN and THEN, then ELSE or nullptr.
// IsNull, Between, InList, InQuery, Exists and Like set negated for their NOT forms, and Quantified sets all for ALL instead of ANY.
struct Expr {
    ExprKind kind = ExprKind::Literal;
    Literal literal;
    std::string table;
    std::string name;
    std::vector<ExprPtr> args;
    std::shared_ptr<Query> query;
    bool negated = false;
    bool distinct = false;
    bool star = false;
    bool all = false;
    std::size_t line = 0;
    std::size_t column = 0;
    // The levels this expression nests as written, as the parser counts them against max_statement_depth.
    std::size_t height = 1;
};

// A select-list entry: an expression with an optional alias, or * (optionally table.*).
struct SelectItem {
    ExprPtr expr;
    std::string alias;
    bool star = false;
    std::string star_table;
};

struct TableRef {
    std::string name;
    std::string alias;
};

enum class JoinType { Inner, Left, Right, Full, Comma };

struct Join {
    JoinType type = JoinType::Inner;
    TableRef table;
    ExprPtr on;
};

// One SELECT block, without the ORDER BY and LIMIT that apply to a whole query.
struct SelectCore {
    bool distinct = false;
    std::vector<SelectItem> items;
    std::optional<TableRef> from;
    std::vector<Join> joins;
    ExprPtr where;
    std::vector<ExprPtr> group_by;
    ExprPtr having;
};

enum class SetOp { Union, UnionAll, Intersect, Except };

struct OrderItem {
    ExprPtr expr;
    bool descending = false;
    std::optional<bool> nulls_first;
};

// SELECT blocks joined left to right by set operations, then ORDER BY, LIMIT, OFFSET and an optional INTO file.
struct Query {
    std::vector<SelectCore> cores;
    std::vector<SetOp> ops;
    std::vector<OrderItem> order_by;
    std::optional<std::int64_t> limit;
    std::optional<std::int64_t> offset;
    std::string into;
};

struct ColumnDef {
    std::string name;
    DataType type = DataType::String;
    bool not_null = false;
    bool unique = false;
};

struct CreateDatabase {
    std::string name;
    bool if_not_exists = false;
};

struct DropDatabase {
    std::string name;
    bool if_exists = false;
};

struct UseDatabase {
    std::string name;
};

// Columns, a file to load, or both, where explicit columns override the types the file would imply.
struct CreateTable {
    std::string name;
    bool if_not_exists = false;
    std::vector<ColumnDef> columns;
    std::string from_file;
};

struct DropTable {
    std::string name;
    bool if_exists = false;
};

// Rows from VALUES lists or from a query, into all columns or the listed ones.
struct Insert {
    std::string table;
    std::vector<std::string> columns;
    std::vector<std::vector<ExprPtr>> rows;
    std::shared_ptr<Query> query;
};

struct Update {
    std::string table;
    std::vector<std::pair<std::string, ExprPtr>> assignments;
    ExprPtr where;
};

struct Delete {
    std::string table;
    ExprPtr where;
};

struct ShowDatabases {};

struct ShowTables {};

struct Describe {
    std::string table;
};

struct Select {
    std::shared_ptr<Query> query;
};

using Statement = std::variant<CreateDatabase, DropDatabase, UseDatabase, CreateTable, DropTable, Insert, Update, Delete,
                               ShowDatabases, ShowTables, Describe, Select>;

}

#endif
