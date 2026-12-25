#include "rqe/sql/parser.hpp"
#include "rqe/sql/lexer.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstdlib>
#include <limits>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>

namespace rqe::sql {

namespace {

std::string upper(std::string_view text) {
    std::string result{text};
    for (char& c : result) {
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    }
    return result;
}

// Words that end an expression or a clause, so they never read as bare names or aliases.
bool reserved(std::string_view word) {
    static constexpr std::array<std::string_view, 50> words{
        "SELECT", "FROM", "WHERE", "GROUP", "BY", "HAVING", "ORDER", "LIMIT", "OFFSET", "UNION", "ALL", "INTERSECT",
        "EXCEPT", "JOIN", "INNER", "LEFT", "RIGHT", "FULL", "OUTER", "CROSS", "ON", "AND", "OR", "NOT", "AS", "INTO",
        "VALUES", "SET", "IS", "NULL", "IN", "BETWEEN", "LIKE", "CASE", "WHEN", "THEN", "ELSE", "END", "EXISTS",
        "DISTINCT", "ASC", "DESC", "NULLS", "TRUE", "FALSE", "ANY", "SOME", "ESCAPE", "USING", "NATURAL"};
    const std::string key = upper(word);
    return std::find(words.begin(), words.end(), key) != words.end();
}

// The levels a query adds when planned and run, one for each set operation and joined table, plus its deepest expression.
std::size_t depth(const Query& query) {
    std::size_t deepest = 0;
    const auto deeper = [&](const ExprPtr& expr, std::size_t joined) {
        deepest = std::max(deepest, joined + (expr ? expr->height : 0));
    };
    for (const auto& core : query.cores) {
        const std::size_t joined = core.joins.size();
        deeper(core.where, joined);
        deeper(core.having, joined);
        for (const auto& item : core.items) {
            deeper(item.expr, joined);
        }
        for (const auto& join : core.joins) {
            deeper(join.on, joined);
        }
        for (const auto& key : core.group_by) {
            deeper(key, joined);
        }
    }
    for (const auto& item : query.order_by) {
        deeper(item.expr, 0);
    }
    return query.ops.size() + deepest;
}

class Parser {
public:
    explicit Parser(std::vector<Token> tokens) : tokens_(std::move(tokens)) {}

    std::vector<Statement> statements() {
        std::vector<Statement> result;
        while (true) {
            while (symbol(";")) {
            }
            if (at_end()) {
                return result;
            }
            result.push_back(statement());
            if (!at_end() && !symbol(";")) {
                fail("expected ';' or the end of the statement");
            }
        }
    }

private:
    const Token& peek(std::size_t ahead = 0) const {
        return tokens_[std::min(position_ + ahead, tokens_.size() - 1)];
    }

    bool at_end() const {
        return peek().kind == TokenKind::End;
    }

    const Token& advance() {
        const Token& token = tokens_[position_];
        if (!at_end()) {
            position_++;
        }
        return token;
    }

    [[noreturn]] void fail(std::string_view message) const {
        const Token& token = peek();
        const std::string found = token.kind == TokenKind::End ? "the end of the input" : "'" + token.text + "'";
        throw std::invalid_argument(located(token, std::string{message} + ", found " + found));
    }

    bool is_keyword(std::string_view keyword, std::size_t ahead = 0) const {
        const Token& token = peek(ahead);
        return token.kind == TokenKind::Word && upper(token.text) == keyword;
    }

    bool keyword(std::string_view word) {
        if (is_keyword(word)) {
            advance();
            return true;
        }
        return false;
    }

    void expect_keyword(std::string_view word) {
        if (!keyword(word)) {
            fail("expected " + std::string{word});
        }
    }

    bool is_symbol(std::string_view text, std::size_t ahead = 0) const {
        const Token& token = peek(ahead);
        return token.kind == TokenKind::Symbol && token.text == text;
    }

    bool symbol(std::string_view text) {
        if (is_symbol(text)) {
            advance();
            return true;
        }
        return false;
    }

    void expect_symbol(std::string_view text) {
        if (!symbol(text)) {
            fail("expected '" + std::string{text} + "'");
        }
    }

    bool is_name(std::size_t ahead = 0) const {
        const Token& token = peek(ahead);
        return token.kind == TokenKind::QuotedWord || (token.kind == TokenKind::Word && !reserved(token.text));
    }

    std::string name(std::string_view what) {
        if (!is_name()) {
            fail("expected " + std::string{what});
        }
        return advance().text;
    }

    std::string string_literal(std::string_view what) {
        if (peek().kind != TokenKind::String) {
            fail("expected " + std::string{what} + " as a quoted string");
        }
        return advance().text;
    }

    std::int64_t count(std::string_view what) {
        if (peek().kind != TokenKind::Integer) {
            fail("expected " + std::string{what} + " as a whole number");
        }
        const std::string& text = peek().text;
        std::int64_t value = 0;
        const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
        if (error != std::errc{} || end != text.data() + text.size()) {
            fail(std::string{what} + " is too large");
        }
        advance();
        return value;
    }

    ExprPtr node(ExprKind kind, const Token& at) {
        auto expr = std::make_unique<Expr>();
        expr->kind = kind;
        expr->line = at.line;
        expr->column = at.column;
        return expr;
    }

    // Holds one level open while a nested construct parses, so input nested too deeply stops before the parser's own stack runs out.
    class Level {
    public:
        explicit Level(Parser& parser) : parser_(parser) {
            parser_.require_depth(parser_.open_ + 1);
            parser_.open_++;
        }

        ~Level() {
            parser_.open_--;
        }

        Level(const Level&) = delete;
        Level& operator=(const Level&) = delete;

    private:
        Parser& parser_;
    };

    // Rejects a statement whose levels pass max_statement_depth, naming the position the parser has reached.
    void require_depth(std::size_t levels) const {
        if (levels > max_statement_depth) {
            throw std::invalid_argument(
                located(peek(), "the statement is nested more than " + std::to_string(max_statement_depth) + " levels deep"));
        }
    }

    // Raises an expression's height to at least the given levels, rejecting a statement that grows too deep.
    void deepen(Expr& expr, std::size_t levels) const {
        require_depth(levels);
        expr.height = std::max(expr.height, levels);
    }

    // Attaches an operand, which may be absent, one level below the expression that holds it.
    void add(Expr& expr, ExprPtr operand) const {
        if (operand) {
            deepen(expr, operand->height + 1);
        }
        expr.args.push_back(std::move(operand));
    }

    // Parses the subquery an expression holds, which then counts subquery_levels above the subquery's own depth.
    void subquery(Expr& expr) {
        const Level level{*this};
        expr.query = std::make_shared<Query>(query());
        deepen(expr, subquery_levels + depth(*expr.query));
    }

    Statement statement() {
        if (is_keyword("SELECT") || is_symbol("(")) {
            return Select{std::make_shared<Query>(query())};
        }
        if (keyword("CREATE")) {
            if (keyword("DATABASE")) {
                CreateDatabase create;
                create.if_not_exists = if_not_exists();
                create.name = name("a database name");
                return create;
            }
            expect_keyword("TABLE");
            return create_table();
        }
        if (keyword("DROP")) {
            if (keyword("DATABASE")) {
                DropDatabase drop;
                drop.if_exists = if_exists();
                drop.name = name("a database name");
                return drop;
            }
            expect_keyword("TABLE");
            DropTable drop;
            drop.if_exists = if_exists();
            drop.name = name("a table name");
            return drop;
        }
        if (keyword("USE")) {
            return UseDatabase{name("a database name")};
        }
        if (keyword("INSERT")) {
            return insert();
        }
        if (keyword("UPDATE")) {
            return update();
        }
        if (keyword("DELETE")) {
            expect_keyword("FROM");
            Delete remove;
            remove.table = name("a table name");
            if (keyword("WHERE")) {
                remove.where = expression();
            }
            return remove;
        }
        if (keyword("SHOW")) {
            if (keyword("DATABASES")) {
                return ShowDatabases{};
            }
            expect_keyword("TABLES");
            return ShowTables{};
        }
        if (keyword("DESCRIBE") || keyword("DESC")) {
            return Describe{name("a table name")};
        }
        fail("expected a statement such as SELECT, CREATE, INSERT, UPDATE or DELETE");
    }

    bool if_not_exists() {
        if (keyword("IF")) {
            expect_keyword("NOT");
            expect_keyword("EXISTS");
            return true;
        }
        return false;
    }

    bool if_exists() {
        if (keyword("IF")) {
            expect_keyword("EXISTS");
            return true;
        }
        return false;
    }

    Statement create_table() {
        CreateTable create;
        create.if_not_exists = if_not_exists();
        create.name = name("a table name");
        if (symbol("(")) {
            do {
                create.columns.push_back(column_definition());
            } while (symbol(","));
            expect_symbol(")");
        }
        if (keyword("FROM")) {
            create.from_file = string_literal("a file name");
        }
        if (create.columns.empty() && create.from_file.empty()) {
            fail("expected column definitions or FROM 'file'");
        }
        return create;
    }

    ColumnDef column_definition() {
        ColumnDef column;
        column.name = name("a column name");
        column.type = type_name();
        while (true) {
            if (keyword("NOT")) {
                expect_keyword("NULL");
                column.not_null = true;
            } else if (keyword("NULL")) {
                column.not_null = false;
            } else if (keyword("UNIQUE")) {
                column.unique = true;
            } else if (keyword("PRIMARY")) {
                expect_keyword("KEY");
                column.not_null = true;
                column.unique = true;
            } else {
                return column;
            }
        }
    }

    DataType type_name() {
        if (peek().kind != TokenKind::Word) {
            fail("expected a column type");
        }
        const std::string type = upper(advance().text);
        DataType result = DataType::String;
        if (type == "INT" || type == "INTEGER" || type == "BIGINT" || type == "SMALLINT" || type == "INT64") {
            result = DataType::Int64;
        } else if (type == "REAL" || type == "FLOAT" || type == "DOUBLE" || type == "DECIMAL" || type == "NUMERIC") {
            result = DataType::Double;
            keyword("PRECISION");
        } else if (type == "TEXT" || type == "STRING" || type == "VARCHAR" || type == "CHAR") {
            result = DataType::String;
        } else if (type == "BOOL" || type == "BOOLEAN") {
            result = DataType::Boolean;
        } else {
            position_--;
            fail("expected a column type such as INTEGER, DOUBLE, TEXT or BOOLEAN");
        }
        // Lengths and precisions are accepted for familiarity but not enforced.
        if (symbol("(")) {
            count("a length");
            if (symbol(",")) {
                count("a scale");
            }
            expect_symbol(")");
        }
        return result;
    }

    Statement insert() {
        expect_keyword("INTO");
        Insert insert;
        insert.table = name("a table name");
        if (is_symbol("(") && !is_keyword("SELECT", 1)) {
            advance();
            do {
                insert.columns.push_back(name("a column name"));
            } while (symbol(","));
            expect_symbol(")");
        }
        if (keyword("VALUES")) {
            do {
                expect_symbol("(");
                std::vector<ExprPtr> row;
                do {
                    row.push_back(expression());
                } while (symbol(","));
                expect_symbol(")");
                insert.rows.push_back(std::move(row));
            } while (symbol(","));
        } else if (is_keyword("SELECT") || is_symbol("(")) {
            insert.query = std::make_shared<Query>(query());
        } else {
            fail("expected VALUES or SELECT");
        }
        return insert;
    }

    Statement update() {
        Update update;
        update.table = name("a table name");
        expect_keyword("SET");
        do {
            std::string column = name("a column name");
            expect_symbol("=");
            update.assignments.emplace_back(std::move(column), expression());
        } while (symbol(","));
        if (keyword("WHERE")) {
            update.where = expression();
        }
        return update;
    }

    Query query() {
        Query result;
        result.cores.push_back(select_core());
        while (true) {
            if (keyword("UNION")) {
                if (keyword("ALL")) {
                    result.ops.push_back(SetOp::UnionAll);
                } else {
                    keyword("DISTINCT");
                    result.ops.push_back(SetOp::Union);
                }
            } else if (keyword("INTERSECT")) {
                result.ops.push_back(SetOp::Intersect);
            } else if (keyword("EXCEPT")) {
                result.ops.push_back(SetOp::Except);
            } else {
                break;
            }
            result.cores.push_back(select_core());
        }
        if (keyword("ORDER")) {
            expect_keyword("BY");
            do {
                OrderItem item;
                item.expr = expression();
                if (keyword("DESC")) {
                    item.descending = true;
                } else {
                    keyword("ASC");
                }
                if (keyword("NULLS")) {
                    if (keyword("FIRST")) {
                        item.nulls_first = true;
                    } else {
                        expect_keyword("LAST");
                        item.nulls_first = false;
                    }
                }
                result.order_by.push_back(std::move(item));
            } while (symbol(","));
        }
        if (keyword("LIMIT")) {
            result.limit = count("a row limit");
            if (keyword("OFFSET")) {
                result.offset = count("a row offset");
            }
        }
        if (keyword("INTO")) {
            result.into = string_literal("an output file");
        }
        require_depth(depth(result));
        return result;
    }

    // A parenthesized query counts as one SELECT block, so set operations can be grouped.
    SelectCore select_core() {
        if (is_symbol("(") && (is_keyword("SELECT", 1) || is_symbol("(", 1))) {
            advance();
            const Level level{*this};
            Query inner = query();
            expect_symbol(")");
            if (inner.cores.size() != 1 || !inner.order_by.empty() || inner.limit || !inner.into.empty()) {
                fail("a parenthesized query in a set operation must be a single SELECT");
            }
            return std::move(inner.cores.front());
        }
        expect_keyword("SELECT");
        SelectCore core;
        if (keyword("DISTINCT")) {
            core.distinct = true;
        } else {
            keyword("ALL");
        }
        do {
            core.items.push_back(select_item());
        } while (symbol(","));
        if (keyword("FROM")) {
            core.from = table_ref();
            joins(core);
        }
        if (keyword("WHERE")) {
            core.where = expression();
        }
        if (keyword("GROUP")) {
            expect_keyword("BY");
            do {
                core.group_by.push_back(expression());
            } while (symbol(","));
        }
        if (keyword("HAVING")) {
            core.having = expression();
        }
        return core;
    }

    SelectItem select_item() {
        SelectItem item;
        if (symbol("*")) {
            item.star = true;
            return item;
        }
        if (is_name() && is_symbol(".", 1) && is_symbol("*", 2)) {
            item.star = true;
            item.star_table = advance().text;
            advance();
            advance();
            return item;
        }
        item.expr = expression();
        if (keyword("AS")) {
            item.alias = name("an alias");
        } else if (is_name()) {
            item.alias = advance().text;
        }
        return item;
    }

    TableRef table_ref() {
        TableRef table;
        table.name = name("a table name");
        if (keyword("AS")) {
            table.alias = name("an alias");
        } else if (is_name()) {
            table.alias = advance().text;
        }
        return table;
    }

    void joins(SelectCore& core) {
        while (true) {
            Join join;
            if (symbol(",")) {
                join.type = JoinType::Comma;
                join.table = table_ref();
                core.joins.push_back(std::move(join));
                continue;
            }
            if (keyword("JOIN")) {
                join.type = JoinType::Inner;
            } else if (keyword("INNER")) {
                expect_keyword("JOIN");
                join.type = JoinType::Inner;
            } else if (keyword("LEFT") || keyword("RIGHT") || keyword("FULL")) {
                const std::string side = upper(tokens_[position_ - 1].text);
                join.type = side == "LEFT" ? JoinType::Left : side == "RIGHT" ? JoinType::Right : JoinType::Full;
                keyword("OUTER");
                expect_keyword("JOIN");
            } else if (keyword("OUTER")) {
                expect_keyword("JOIN");
                join.type = JoinType::Full;
            } else {
                return;
            }
            join.table = table_ref();
            expect_keyword("ON");
            join.on = expression();
            core.joins.push_back(std::move(join));
        }
    }

    ExprPtr expression() {
        const Level level{*this};
        return or_expression();
    }

    ExprPtr binary(std::string op, ExprPtr left, ExprPtr right, const Token& at) {
        auto expr = node(ExprKind::Binary, at);
        expr->name = std::move(op);
        add(*expr, std::move(left));
        add(*expr, std::move(right));
        return expr;
    }

    ExprPtr or_expression() {
        ExprPtr left = and_expression();
        while (is_keyword("OR")) {
            const Token at = advance();
            left = binary("OR", std::move(left), and_expression(), at);
        }
        return left;
    }

    ExprPtr and_expression() {
        ExprPtr left = not_expression();
        while (is_keyword("AND")) {
            const Token at = advance();
            left = binary("AND", std::move(left), not_expression(), at);
        }
        return left;
    }

    ExprPtr not_expression() {
        if (is_keyword("NOT") && !is_keyword("EXISTS", 1)) {
            const Token at = advance();
            auto expr = node(ExprKind::Unary, at);
            expr->name = "NOT";
            const Level level{*this};
            add(*expr, not_expression());
            return expr;
        }
        return predicate();
    }

    ExprPtr predicate() {
        ExprPtr left = additive();
        const Token at = peek();
        if (keyword("IS")) {
            auto expr = node(ExprKind::IsNull, at);
            expr->negated = keyword("NOT");
            expect_keyword("NULL");
            add(*expr, std::move(left));
            return expr;
        }
        const bool negated = is_keyword("NOT") &&
                             (is_keyword("BETWEEN", 1) || is_keyword("IN", 1) || is_keyword("LIKE", 1));
        if (negated) {
            advance();
        }
        if (keyword("BETWEEN")) {
            auto expr = node(ExprKind::Between, at);
            expr->negated = negated;
            add(*expr, std::move(left));
            add(*expr, additive());
            expect_keyword("AND");
            add(*expr, additive());
            return expr;
        }
        if (keyword("IN")) {
            expect_symbol("(");
            if (is_keyword("SELECT")) {
                auto expr = node(ExprKind::InQuery, at);
                expr->negated = negated;
                add(*expr, std::move(left));
                subquery(*expr);
                expect_symbol(")");
                return expr;
            }
            auto expr = node(ExprKind::InList, at);
            expr->negated = negated;
            add(*expr, std::move(left));
            do {
                add(*expr, expression());
            } while (symbol(","));
            expect_symbol(")");
            return expr;
        }
        if (keyword("LIKE")) {
            auto expr = node(ExprKind::Like, at);
            expr->negated = negated;
            add(*expr, std::move(left));
            add(*expr, additive());
            if (keyword("ESCAPE")) {
                add(*expr, additive());
            }
            return expr;
        }
        static constexpr std::array<std::string_view, 7> comparisons{"=", "<>", "!=", "<", "<=", ">", ">="};
        for (const auto op : comparisons) {
            if (!is_symbol(op)) {
                continue;
            }
            advance();
            if (is_keyword("ANY") || is_keyword("SOME") || is_keyword("ALL")) {
                auto expr = node(ExprKind::Quantified, at);
                expr->all = upper(advance().text) == "ALL";
                expr->name = op == "!=" ? "<>" : std::string{op};
                expect_symbol("(");
                add(*expr, std::move(left));
                subquery(*expr);
                expect_symbol(")");
                return expr;
            }
            return binary(op == "!=" ? "<>" : std::string{op}, std::move(left), additive(), at);
        }
        return left;
    }

    ExprPtr additive() {
        ExprPtr left = multiplicative();
        while (is_symbol("+") || is_symbol("-") || is_symbol("||")) {
            const Token at = advance();
            left = binary(at.text, std::move(left), multiplicative(), at);
        }
        return left;
    }

    ExprPtr multiplicative() {
        ExprPtr left = unary();
        while (is_symbol("*") || is_symbol("/") || is_symbol("%")) {
            const Token at = advance();
            left = binary(at.text, std::move(left), unary(), at);
        }
        return left;
    }

    ExprPtr unary() {
        if (is_symbol("-") || is_symbol("+")) {
            const Token at = advance();
            // The smallest integer's digits overflow on their own, so a minus sign reads them together with its sign.
            if (at.text == "-" && peek().kind == TokenKind::Integer) {
                std::int64_t value = 0;
                const std::string text = "-" + peek().text;
                const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
                if (error == std::errc{} && end == text.data() + text.size()) {
                    advance();
                    auto expr = node(ExprKind::Literal, at);
                    expr->literal = value;
                    return expr;
                }
            }
            const Level level{*this};
            ExprPtr operand = unary();
            // A sign folds into a literal, so +1 stays a position, and negating the smallest integer gives a decimal, as in SQLite.
            // A folded sign still counts as the level it was written as.
            if (operand->kind == ExprKind::Literal) {
                if (at.text == "+") {
                    deepen(*operand, operand->height + 1);
                    return operand;
                }
                if (auto* real = std::get_if<double>(&operand->literal)) {
                    deepen(*operand, operand->height + 1);
                    *real = -*real;
                    return operand;
                }
                if (auto* integer = std::get_if<std::int64_t>(&operand->literal)) {
                    deepen(*operand, operand->height + 1);
                    if (*integer == std::numeric_limits<std::int64_t>::min()) {
                        operand->literal = -static_cast<double>(*integer);
                    } else {
                        *integer = -*integer;
                    }
                    return operand;
                }
            }
            // A plus sign stays in the tree, so ORDER BY +k reads an input column k before an alias named k.
            auto expr = node(ExprKind::Unary, at);
            expr->name = at.text;
            add(*expr, std::move(operand));
            return expr;
        }
        return primary();
    }

    ExprPtr integer_literal(const Token& at) {
        auto expr = node(ExprKind::Literal, at);
        std::int64_t value = 0;
        const auto [end, error] = std::from_chars(at.text.data(), at.text.data() + at.text.size(), value);
        // An integer too large for 64 bits reads as a decimal.
        if (error == std::errc{} && end == at.text.data() + at.text.size()) {
            expr->literal = value;
        } else {
            expr->literal = std::strtod(at.text.c_str(), nullptr);
        }
        return expr;
    }

    ExprPtr primary() {
        const Token at = peek();
        switch (at.kind) {
            case TokenKind::Integer:
                advance();
                return integer_literal(at);
            case TokenKind::Decimal: {
                advance();
                auto expr = node(ExprKind::Literal, at);
                expr->literal = std::strtod(at.text.c_str(), nullptr);
                return expr;
            }
            case TokenKind::String: {
                advance();
                auto expr = node(ExprKind::Literal, at);
                expr->literal = at.text;
                return expr;
            }
            case TokenKind::QuotedWord:
                return column_reference();
            case TokenKind::Symbol:
                if (symbol("(")) {
                    if (is_keyword("SELECT")) {
                        auto expr = node(ExprKind::Subquery, at);
                        subquery(*expr);
                        expect_symbol(")");
                        return expr;
                    }
                    ExprPtr inner = expression();
                    expect_symbol(")");
                    deepen(*inner, inner->height + 1);
                    return inner;
                }
                fail("expected an expression");
            case TokenKind::End:
                fail("expected an expression");
            case TokenKind::Word:
                break;
        }
        const std::string word = upper(at.text);
        if (word == "NULL" || word == "TRUE" || word == "FALSE") {
            advance();
            auto expr = node(ExprKind::Literal, at);
            if (word != "NULL") {
                expr->literal = word == "TRUE";
            }
            return expr;
        }
        if (word == "EXISTS" || (word == "NOT" && is_keyword("EXISTS", 1))) {
            const bool negated = word == "NOT";
            advance();
            if (negated) {
                advance();
            }
            auto expr = node(ExprKind::Exists, at);
            expr->negated = negated;
            expect_symbol("(");
            subquery(*expr);
            expect_symbol(")");
            return expr;
        }
        if (word == "CASE") {
            return case_expression();
        }
        if (word == "ROWNUM") {
            advance();
            return node(ExprKind::Rownum, at);
        }
        if (is_symbol("(", 1) && !reserved(at.text)) {
            return function_call();
        }
        return column_reference();
    }

    ExprPtr case_expression() {
        const Token at = advance();
        auto expr = node(ExprKind::Case, at);
        add(*expr, is_keyword("WHEN") ? nullptr : expression());
        if (!is_keyword("WHEN")) {
            fail("expected WHEN");
        }
        while (keyword("WHEN")) {
            add(*expr, expression());
            expect_keyword("THEN");
            add(*expr, expression());
        }
        add(*expr, keyword("ELSE") ? expression() : nullptr);
        expect_keyword("END");
        return expr;
    }

    ExprPtr function_call() {
        const Token at = advance();
        auto expr = node(ExprKind::Function, at);
        expr->name = upper(at.text);
        expect_symbol("(");
        if (symbol("*")) {
            expr->star = true;
        } else if (!is_symbol(")")) {
            expr->distinct = keyword("DISTINCT");
            do {
                add(*expr, expression());
            } while (symbol(","));
        }
        expect_symbol(")");
        return expr;
    }

    ExprPtr column_reference() {
        const Token at = peek();
        auto expr = node(ExprKind::Column, at);
        expr->name = name("a column name");
        if (symbol(".")) {
            expr->table = std::move(expr->name);
            expr->name = name("a column name");
        }
        return expr;
    }

    std::vector<Token> tokens_;
    std::size_t position_ = 0;
    // The levels of the constructs still parsing, which Level counts.
    std::size_t open_ = 0;
};

}

std::vector<Statement> parse_statements(std::string_view text) {
    return Parser{tokenize(text)}.statements();
}

bool ends_statement(std::string_view text) {
    try {
        const auto tokens = tokenize(text);
        return tokens.size() >= 2 && tokens[tokens.size() - 2].kind == TokenKind::Symbol &&
               tokens[tokens.size() - 2].text == ";";
    } catch (const std::invalid_argument&) {
        // An open string or comment means the statement continues on the next line.
        return false;
    }
}

}
