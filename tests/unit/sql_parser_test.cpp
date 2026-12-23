#include "rqe/sql/lexer.hpp"
#include "rqe/sql/parser.hpp"
#include "common/test_helpers.hpp"

#include <cstdint>
#include <stdexcept>
#include <string>
#include <variant>
#include <vector>

namespace {

using namespace rqe;
using namespace rqe::sql;
using rqe::test::require;
using rqe::test::require_throws_with;

Statement only(std::string_view text) {
    auto statements = parse_statements(text);
    require(statements.size() == 1, "expected exactly one statement");
    return std::move(statements.front());
}

const Query& query_of(const Statement& statement) {
    require(std::holds_alternative<Select>(statement), "expected a SELECT");
    return *std::get<Select>(statement).query;
}

void test_tokens() {
    const auto tokens = tokenize("SELECT a1, 'it''s', \"Odd Name\", 42, 3.5e2, .5 -- note\n<> != >= || /* x */ ;");
    const std::vector<std::pair<TokenKind, std::string>> expected{
        {TokenKind::Word, "SELECT"}, {TokenKind::Word, "a1"}, {TokenKind::Symbol, ","}, {TokenKind::String, "it's"},
        {TokenKind::Symbol, ","}, {TokenKind::QuotedWord, "Odd Name"}, {TokenKind::Symbol, ","},
        {TokenKind::Integer, "42"}, {TokenKind::Symbol, ","}, {TokenKind::Decimal, "3.5e2"}, {TokenKind::Symbol, ","},
        {TokenKind::Decimal, ".5"}, {TokenKind::Symbol, "<>"}, {TokenKind::Symbol, "!="}, {TokenKind::Symbol, ">="},
        {TokenKind::Symbol, "||"}, {TokenKind::Symbol, ";"}, {TokenKind::End, ""}};
    require(tokens.size() == expected.size(), "wrong token count");
    for (std::size_t i = 0; i < expected.size(); i++) {
        require(tokens[i].kind == expected[i].first && tokens[i].text == expected[i].second, "wrong token");
    }
    require(tokens[12].line == 2 && tokens[12].column == 1, "a token after a line break has the wrong position");
    require_throws_with<std::invalid_argument>([] { (void)tokenize("SELECT 'open"); }, "line 1, column 8: unterminated string",
                                               "an unterminated string was accepted");
    require_throws_with<std::invalid_argument>([] { (void)tokenize("SELECT\n  @"); }, "line 2, column 3: unexpected character",
                                               "an unknown character was accepted");
    require_throws_with<std::invalid_argument>([] { (void)tokenize("/* never closed"); }, "unterminated comment",
                                               "an unterminated comment was accepted");
}

void test_definitions() {
    auto statements = parse_statements(
        "create database if not exists school; use school;"
        "CREATE TABLE students (id INTEGER PRIMARY KEY, name VARCHAR(40) NOT NULL, gpa DOUBLE PRECISION, active BOOL);"
        "CREATE TABLE grades FROM 'grades.csv'; drop table if exists old; DROP DATABASE scratch;"
        "SHOW DATABASES; show tables; describe students");
    require(statements.size() == 9, "wrong statement count");
    require(std::get<CreateDatabase>(statements[0]).if_not_exists && std::get<CreateDatabase>(statements[0]).name == "school",
            "CREATE DATABASE parsed wrongly");
    require(std::get<UseDatabase>(statements[1]).name == "school", "USE parsed wrongly");
    const auto& table = std::get<CreateTable>(statements[2]);
    require(table.columns.size() == 4 && table.columns[0].type == DataType::Int64 && table.columns[0].unique &&
                table.columns[0].not_null && table.columns[1].type == DataType::String && table.columns[1].not_null &&
                table.columns[2].type == DataType::Double && !table.columns[2].not_null &&
                table.columns[3].type == DataType::Boolean,
            "CREATE TABLE columns parsed wrongly");
    require(std::get<CreateTable>(statements[3]).from_file == "grades.csv", "CREATE TABLE FROM parsed wrongly");
    require(std::get<DropTable>(statements[4]).if_exists && std::get<DropDatabase>(statements[5]).name == "scratch",
            "DROP parsed wrongly");
    require(std::holds_alternative<ShowDatabases>(statements[6]) && std::holds_alternative<ShowTables>(statements[7]) &&
                std::get<Describe>(statements[8]).table == "students",
            "SHOW or DESCRIBE parsed wrongly");
}

void test_changes() {
    const auto insert = only("INSERT INTO t (a, b) VALUES (1, 'x'), (-2, NULL)");
    const auto& values = std::get<Insert>(insert);
    require(values.columns.size() == 2 && values.rows.size() == 2 && values.rows[1].size() == 2, "INSERT shape is wrong");
    require(std::get<std::int64_t>(values.rows[1][0]->literal) == -2, "a negative literal was not folded");
    require(std::holds_alternative<std::monostate>(values.rows[1][1]->literal), "NULL was not a NULL literal");
    require(std::get<Insert>(only("insert into t select * from u")).query != nullptr, "INSERT SELECT lost its query");
    const auto update = only("UPDATE t SET a = a + 1, b = 'y' WHERE c IS NOT NULL");
    const auto& set = std::get<Update>(update);
    require(set.assignments.size() == 2 && set.assignments[0].second->kind == ExprKind::Binary && set.where != nullptr &&
                set.where->kind == ExprKind::IsNull && set.where->negated,
            "UPDATE parsed wrongly");
    require(std::get<Delete>(only("DELETE FROM t")).where == nullptr, "DELETE without WHERE kept a condition");
}

void test_select_clauses() {
    const auto statement = only(
        "SELECT DISTINCT s.name AS who, COUNT(*) n, COUNT(DISTINCT e.no), t.* FROM students s "
        "LEFT OUTER JOIN enrollment AS e ON s.id = e.id INNER JOIN courses c ON c.no = e.no, other "
        "WHERE s.year IN ('junior', 'senior') AND e.grade NOT LIKE 'D%' GROUP BY s.name HAVING COUNT(*) > 1 "
        "ORDER BY n DESC NULLS LAST, who LIMIT 10 OFFSET 5 INTO 'out.csv'");
    const auto& query = query_of(statement);
    const auto& core = query.cores.front();
    require(core.distinct && core.items.size() == 4 && core.items[0].alias == "who" && core.items[1].alias == "n",
            "select list parsed wrongly");
    require(core.items[1].expr->star && core.items[2].expr->distinct && core.items[3].star &&
                core.items[3].star_table == "t",
            "aggregates or stars parsed wrongly");
    require(core.from->name == "students" && core.from->alias == "s" && core.joins.size() == 3 &&
                core.joins[0].type == JoinType::Left && core.joins[1].type == JoinType::Inner &&
                core.joins[2].type == JoinType::Comma && core.joins[0].table.alias == "e",
            "joins parsed wrongly");
    require(core.where->name == "AND" && core.where->args[0]->kind == ExprKind::InList &&
                core.where->args[1]->kind == ExprKind::Like && core.where->args[1]->negated,
            "WHERE parsed wrongly");
    require(core.group_by.size() == 1 && core.having != nullptr, "GROUP BY or HAVING parsed wrongly");
    require(query.order_by.size() == 2 && query.order_by[0].descending && query.order_by[0].nulls_first == false &&
                query.limit == 10 && query.offset == 5 && query.into == "out.csv",
            "ORDER BY, LIMIT or INTO parsed wrongly");
}

void test_precedence_and_predicates() {
    const auto statement = only("SELECT a + b * 2 - -c, x OR y AND NOT z, k BETWEEN 1 AND 3, v NOT IN (SELECT w FROM t), "
                                "CASE WHEN a > 1 THEN 'big' ELSE 'small' END, EXISTS (SELECT 1 FROM t), "
                                "q > ALL (SELECT r FROM t), ROWNUM, f || 'x' FROM t WHERE ROWNUM <= 5");
    const auto& items = query_of(statement).cores.front().items;
    const auto& sum = *items[0].expr;
    require(sum.name == "-" && sum.args[0]->name == "+" && sum.args[0]->args[1]->name == "*" &&
                sum.args[1]->kind == ExprKind::Unary,
            "arithmetic precedence is wrong");
    const auto& logic = *items[1].expr;
    require(logic.name == "OR" && logic.args[1]->name == "AND" && logic.args[1]->args[1]->name == "NOT",
            "logical precedence is wrong");
    require(items[2].expr->kind == ExprKind::Between && items[3].expr->kind == ExprKind::InQuery && items[3].expr->negated,
            "BETWEEN or NOT IN parsed wrongly");
    require(items[4].expr->kind == ExprKind::Case && items[4].expr->args.size() == 4 && items[4].expr->args[0] == nullptr,
            "CASE parsed wrongly");
    require(items[5].expr->kind == ExprKind::Exists && items[6].expr->kind == ExprKind::Quantified && items[6].expr->all,
            "EXISTS or ALL parsed wrongly");
    require(items[7].expr->kind == ExprKind::Rownum && items[8].expr->name == "||", "ROWNUM or || parsed wrongly");
}

void test_signs() {
    const auto statement = only("SELECT -9223372036854775808, - -9223372036854775808, -9223372036854775809, -+5, +7, +k FROM t");
    const auto& items = query_of(statement).cores.front().items;
    const auto literal = [&](std::size_t i) -> const Literal& { return items[i].expr->literal; };
    require(std::holds_alternative<std::int64_t>(literal(0)) && std::get<std::int64_t>(literal(0)) == INT64_MIN,
            "the smallest integer was not read as an integer");
    require(std::holds_alternative<double>(literal(1)) && std::get<double>(literal(1)) == 9223372036854775808.0 &&
                std::holds_alternative<double>(literal(2)),
            "an integer beyond 64 bits was not read as a decimal");
    require(items[3].expr->kind == ExprKind::Literal && std::get<std::int64_t>(literal(3)) == -5 &&
                items[4].expr->kind == ExprKind::Literal && std::get<std::int64_t>(literal(4)) == 7,
            "a sign did not fold into a literal");
    require(items[5].expr->kind == ExprKind::Unary && items[5].expr->name == "+" && items[5].expr->args[0]->kind == ExprKind::Column,
            "a plus sign on a column was dropped");
}

void test_set_operations() {
    const auto statement = only("SELECT a FROM t UNION SELECT a FROM u UNION ALL (SELECT a FROM v) EXCEPT SELECT a FROM w "
                                "INTERSECT SELECT a FROM x ORDER BY 1");
    const auto& query = query_of(statement);
    require(query.cores.size() == 5 && query.ops.size() == 4 && query.ops[0] == SetOp::Union &&
                query.ops[1] == SetOp::UnionAll && query.ops[2] == SetOp::Except && query.ops[3] == SetOp::Intersect &&
                query.order_by.size() == 1,
            "set operations parsed wrongly");
}

void test_errors_name_the_position() {
    require_throws_with<std::invalid_argument>([] { (void)parse_statements("SELECT a FROM"); },
                                               "line 1, column 14: expected a table name, found the end of the input",
                                               "a missing table name was accepted");
    require_throws_with<std::invalid_argument>([] { (void)parse_statements("SELECT a\nFROM t\nWHERE (a = 1"); },
                                               "line 3, column 13: expected ')'", "an unclosed parenthesis was accepted");
    require_throws_with<std::invalid_argument>([] { (void)parse_statements("CREATE TABLE t (a BLOB)"); },
                                               "expected a column type", "an unknown type was accepted");
    require_throws_with<std::invalid_argument>([] { (void)parse_statements("SELECT 1 SELECT 2"); },
                                               "expected ';' or the end of the statement",
                                               "two statements without a separator were accepted");
    require_throws_with<std::invalid_argument>([] { (void)parse_statements("FROB t"); }, "expected a statement",
                                               "an unknown statement was accepted");
}

void test_statement_end() {
    require(ends_statement("SELECT 1;") && ends_statement("SELECT ';';  -- done\n"), "a complete statement was missed");
    require(!ends_statement("SELECT 1") && !ends_statement("SELECT ';") && !ends_statement("SELECT 1; /* open"),
            "an incomplete statement counted as complete");
}

}

int main() {
    return rqe::test::run_tests({
        {"tokens", test_tokens},
        {"definitions", test_definitions},
        {"changes", test_changes},
        {"select clauses", test_select_clauses},
        {"precedence and predicates", test_precedence_and_predicates},
        {"signs", test_signs},
        {"set operations", test_set_operations},
        {"errors name the position", test_errors_name_the_position},
        {"statement end", test_statement_end},
    });
}
