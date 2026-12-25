#include "rqe/expression/parse.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>

namespace rqe {

namespace {

[[noreturn]] void reject(const std::string& reason) {
    throw std::invalid_argument(reason);
}

std::string lower(std::string_view text) {
    std::string result;
    for (const char c : text) {
        result.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    return result;
}

std::string_view trim(std::string_view text) {
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front()))) {
        text.remove_prefix(1);
    }
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back()))) {
        text.remove_suffix(1);
    }
    return text;
}

// Splits at commas outside parentheses and quotes, rejecting empty items.
std::vector<std::string_view> split_list(std::string_view text, const char* what) {
    std::vector<std::string_view> items;
    int depth = 0;
    bool quoted = false;
    std::size_t start = 0;
    for (std::size_t i = 0; i <= text.size(); i++) {
        if (i < text.size()) {
            const char c = text[i];
            quoted = c == '\'' ? !quoted : quoted;
            depth += !quoted && c == '(' ? 1 : (!quoted && c == ')' ? -1 : 0);
            if (quoted || depth > 0 || c != ',') {
                continue;
            }
        }
        const auto item = trim(text.substr(start, i - start));
        if (item.empty()) {
            reject(std::string{"empty item in "} + what + " '" + std::string{text} + "'");
        }
        items.push_back(item);
        start = i + 1;
    }
    return items;
}

std::size_t resolve(std::string_view name, const Schema& schema) {
    if (const auto index = schema.find(name)) {
        return *index;
    }
    std::string columns;
    for (std::size_t i = 0; i < schema.column_count(); i++) {
        columns += (i == 0 ? "" : ", ") + schema.column(i).name;
    }
    reject("unknown column '" + std::string{name} + "' (columns: " + columns + ")");
}

enum class TokenKind { Identifier, Number, String, Symbol, End };

struct Token {
    TokenKind kind;
    std::string text;
};

bool is_identifier_start(char c) {
    return std::isalpha(static_cast<unsigned char>(c)) || c == '_';
}

bool is_identifier_part(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '.';
}

// A minus sign starts a number only where an operand may begin, after an operator or at the start.
std::vector<Token> tokenize(std::string_view text) {
    std::vector<Token> tokens;
    std::size_t i = 0;
    const auto operand_may_start = [&] {
        return tokens.empty() || (tokens.back().kind == TokenKind::Symbol && tokens.back().text != ")");
    };
    while (i < text.size()) {
        const char c = text[i];
        if (std::isspace(static_cast<unsigned char>(c))) {
            i++;
        } else if (is_identifier_start(c)) {
            const std::size_t start = i;
            while (i < text.size() && is_identifier_part(text[i])) {
                i++;
            }
            tokens.push_back({TokenKind::Identifier, std::string{text.substr(start, i - start)}});
        } else if (std::isdigit(static_cast<unsigned char>(c)) ||
                   (c == '-' && i + 1 < text.size() && std::isdigit(static_cast<unsigned char>(text[i + 1])) &&
                    operand_may_start())) {
            const std::size_t start = i++;
            while (i < text.size() && (std::isalnum(static_cast<unsigned char>(text[i])) || text[i] == '.' ||
                                       ((text[i] == '-' || text[i] == '+') && (text[i - 1] == 'e' || text[i - 1] == 'E')))) {
                i++;
            }
            tokens.push_back({TokenKind::Number, std::string{text.substr(start, i - start)}});
        } else if (c == '\'') {
            std::string value;
            i++;
            while (true) {
                if (i >= text.size()) {
                    reject("unterminated string in '" + std::string{text} + "'");
                }
                if (text[i] == '\'') {
                    if (i + 1 < text.size() && text[i + 1] == '\'') {
                        value.push_back('\'');
                        i += 2;
                        continue;
                    }
                    i++;
                    break;
                }
                value.push_back(text[i++]);
            }
            tokens.push_back({TokenKind::String, std::move(value)});
        } else {
            static const std::array<std::string_view, 11> symbols{"<=", ">=", "<>", "!=", "=", "<", ">", "(", ")",
                                                                  ",", "*"};
            const auto match = std::find_if(symbols.begin(), symbols.end(),
                                            [&](std::string_view symbol) { return text.substr(i).starts_with(symbol); });
            if (match == symbols.end()) {
                reject("unexpected character '" + std::string(1, c) + "' in '" + std::string{text} + "'");
            }
            tokens.push_back({TokenKind::Symbol, std::string{*match}});
            i += match->size();
        }
    }
    tokens.push_back({TokenKind::End, ""});
    return tokens;
}

class Cursor {
public:
    Cursor(std::vector<Token> tokens, std::string_view text) : tokens_(std::move(tokens)), text_(text) {}

    const Token& peek() const {
        return tokens_[position_];
    }

    Token take() {
        return tokens_[position_ == tokens_.size() - 1 ? position_ : position_++];
    }

    bool keyword(std::string_view word) {
        if (peek().kind == TokenKind::Identifier && lower(peek().text) == word) {
            position_++;
            return true;
        }
        return false;
    }

    bool symbol(std::string_view text) {
        if (peek().kind == TokenKind::Symbol && peek().text == text) {
            position_++;
            return true;
        }
        return false;
    }

    void expect_end() const {
        if (peek().kind != TokenKind::End) {
            fail("unexpected '" + peek().text + "'");
        }
    }

    [[noreturn]] void fail(const std::string& reason) const {
        reject(reason + " in '" + std::string{text_} + "'");
    }

private:
    std::vector<Token> tokens_;
    std::size_t position_ = 0;
    std::string_view text_;
};

// A comparison operand: a column, or a literal still waiting for the type of the column it meets.
using Operand = std::variant<std::size_t, Token>;

class ConditionParser {
public:
    ConditionParser(std::string_view text, const Schema& schema) : cursor_(tokenize(text), text), schema_(schema) {}

    Condition parse() {
        auto condition = parse_or().condition;
        cursor_.expect_end();
        return condition;
    }

private:
    // A condition with the levels it nests as written.
    struct Nested {
        Condition condition;
        std::size_t depth;
    };

    // Holds one level open while a parenthesis or NOT parses, so input nested too deeply stops before the stack runs out.
    class Level {
    public:
        explicit Level(ConditionParser& parser) : parser_(parser) {
            parser_.within_limit(parser_.open_ + 1);
            parser_.open_++;
        }

        ~Level() {
            parser_.open_--;
        }

        Level(const Level&) = delete;
        Level& operator=(const Level&) = delete;

    private:
        ConditionParser& parser_;
    };

    // Passes the levels through, or rejects them past the limit without quoting the condition, which is long by nature.
    std::size_t within_limit(std::size_t levels) const {
        if (levels > max_condition_depth) {
            reject("the condition is nested more than " + std::to_string(max_condition_depth) + " levels deep");
        }
        return levels;
    }

    Nested parse_or() {
        auto left = parse_and();
        while (cursor_.keyword("or")) {
            const auto right = parse_and();
            left = {left.condition || right.condition, within_limit(std::max(left.depth, right.depth) + 1)};
        }
        return left;
    }

    Nested parse_and() {
        auto left = parse_not();
        while (cursor_.keyword("and")) {
            const auto right = parse_not();
            left = {left.condition && right.condition, within_limit(std::max(left.depth, right.depth) + 1)};
        }
        return left;
    }

    Nested parse_not() {
        if (cursor_.keyword("not")) {
            const Level level{*this};
            const auto inner = parse_not();
            return {!inner.condition, within_limit(inner.depth + 1)};
        }
        return parse_primary();
    }

    Nested parse_primary() {
        if (cursor_.symbol("(")) {
            const Level level{*this};
            auto inner = parse_or();
            if (!cursor_.symbol(")")) {
                cursor_.fail("missing ')'");
            }
            inner.depth = within_limit(inner.depth + 1);
            return inner;
        }
        const Operand left = parse_operand();
        if (cursor_.keyword("is")) {
            const bool negated = cursor_.keyword("not");
            if (!cursor_.keyword("null")) {
                cursor_.fail("expected NULL after IS");
            }
            if (!std::holds_alternative<std::size_t>(left)) {
                cursor_.fail("IS NULL needs a column");
            }
            const auto test = Condition::is_null(schema_, std::get<std::size_t>(left));
            return {negated ? !test : test, 1};
        }
        const Comparison op = parse_comparison();
        const Operand right = parse_operand();
        const auto* left_column = std::get_if<std::size_t>(&left);
        const auto* right_column = std::get_if<std::size_t>(&right);
        if (left_column && right_column) {
            return {Condition::compare_columns(schema_, *left_column, op, *right_column), 1};
        }
        if (left_column) {
            return {Condition::compare(schema_, *left_column, op, literal(std::get<Token>(right), *left_column)), 1};
        }
        if (right_column) {
            return {Condition::compare(schema_, *right_column, flipped(op), literal(std::get<Token>(left), *right_column)), 1};
        }
        cursor_.fail("a comparison needs at least one column");
    }

    Operand parse_operand() {
        const Token token = cursor_.take();
        if (token.kind == TokenKind::Identifier) {
            if (const auto index = schema_.find(token.text)) {
                return *index;
            }
            const auto word = lower(token.text);
            if (word == "true" || word == "false" || word == "null") {
                return token;
            }
            return resolve(token.text, schema_);
        }
        if (token.kind == TokenKind::Number || token.kind == TokenKind::String) {
            return token;
        }
        cursor_.fail(token.kind == TokenKind::End ? std::string{"incomplete condition"}
                                                   : "unexpected '" + token.text + "'");
    }

    Comparison parse_comparison() {
        static const std::array<std::pair<std::string_view, Comparison>, 7> operators{{
            {"=", Comparison::Equal}, {"!=", Comparison::NotEqual}, {"<>", Comparison::NotEqual},
            {"<", Comparison::Less}, {"<=", Comparison::LessEqual}, {">", Comparison::Greater},
            {">=", Comparison::GreaterEqual}}};
        for (const auto& [text, op] : operators) {
            if (cursor_.symbol(text)) {
                return op;
            }
        }
        cursor_.fail("expected a comparison operator or IS after '" + cursor_.peek().text + "'");
    }

    static Comparison flipped(Comparison op) {
        switch (op) {
            case Comparison::Less: return Comparison::Greater;
            case Comparison::LessEqual: return Comparison::GreaterEqual;
            case Comparison::Greater: return Comparison::Less;
            case Comparison::GreaterEqual: return Comparison::LessEqual;
            default: return op;
        }
    }

    // Converts a literal to the type of the column it is compared with.
    Value literal(const Token& token, std::size_t column) const {
        const Column& target = schema_.column(column);
        const auto word = lower(token.text);
        if (token.kind == TokenKind::Identifier && word == "null") {
            cursor_.fail("a comparison with NULL is never true, so use IS NULL");
        }
        switch (target.type) {
            case DataType::Int64:
                if (token.kind == TokenKind::Number) {
                    std::int64_t value = 0;
                    const auto [end, error] = std::from_chars(token.text.data(), token.text.data() + token.text.size(),
                                                              value);
                    if (error == std::errc{} && end == token.text.data() + token.text.size()) {
                        return Value{value};
                    }
                }
                break;
            case DataType::Double:
                if (token.kind == TokenKind::Number) {
                    double value = 0;
                    const auto [end, error] = std::from_chars(token.text.data(), token.text.data() + token.text.size(),
                                                              value);
                    if (error == std::errc{} && end == token.text.data() + token.text.size()) {
                        return Value{value};
                    }
                }
                break;
            case DataType::Boolean:
                if (token.kind == TokenKind::Identifier && (word == "true" || word == "false")) {
                    return Value{word == "true"};
                }
                break;
            case DataType::String:
                if (token.kind == TokenKind::String) {
                    return Value{std::string_view{token.text}};
                }
                break;
        }
        cursor_.fail("'" + token.text + "' is not a valid literal for column " + target.name);
    }

    Cursor cursor_;
    const Schema& schema_;
    // The levels of the parentheses and NOTs still parsing, starting at one for the comparison every condition ends in.
    std::size_t open_ = 1;
};

}

Schema parse_schema(std::string_view text) {
    std::vector<Column> columns;
    for (const auto item : split_list(text, "schema")) {
        const auto colon = item.find(':');
        if (colon == std::string_view::npos) {
            reject("column '" + std::string{item} + "' needs name:type");
        }
        const auto name = trim(item.substr(0, colon));
        auto type = trim(item.substr(colon + 1));
        const bool nullable = !type.empty() && type.back() == '?';
        if (nullable) {
            type = trim(type.substr(0, type.size() - 1));
        }
        if (name.empty() || !is_identifier_start(name.front()) ||
            !std::all_of(name.begin(), name.end(), [](char c) { return is_identifier_part(c) && c != '.'; })) {
            reject("invalid column name '" + std::string{name} + "'");
        }
        const auto type_name = lower(type);
        DataType data_type{};
        if (type_name == "int64" || type_name == "int" || type_name == "integer" || type_name == "bigint") {
            data_type = DataType::Int64;
        } else if (type_name == "double" || type_name == "float" || type_name == "real") {
            data_type = DataType::Double;
        } else if (type_name == "boolean" || type_name == "bool") {
            data_type = DataType::Boolean;
        } else if (type_name == "string" || type_name == "text" || type_name == "varchar") {
            data_type = DataType::String;
        } else {
            reject("unknown type '" + std::string{type} + "' for column " + std::string{name} +
                   " (use int64, double, boolean or string)");
        }
        for (const auto& existing : columns) {
            if (existing.name == name) {
                reject("duplicate column name '" + std::string{name} + "'");
            }
        }
        columns.emplace_back(std::string{name}, data_type, nullable);
    }
    return Schema{std::move(columns)};
}

Condition parse_condition(std::string_view text, const Schema& schema) {
    return ConditionParser{text, schema}.parse();
}

SortKey parse_sort_key(std::string_view text, const Schema& schema) {
    SortKey key;
    for (const auto item : split_list(text, "key")) {
        Cursor cursor{tokenize(item), item};
        const Token name = cursor.take();
        if (name.kind != TokenKind::Identifier) {
            cursor.fail("expected a column name");
        }
        auto direction = SortDirection::Ascending;
        if (cursor.keyword("desc")) {
            direction = SortDirection::Descending;
        } else {
            (void)cursor.keyword("asc");
        }
        auto nulls = NullOrder::Last;
        if (cursor.keyword("nulls")) {
            if (cursor.keyword("first")) {
                nulls = NullOrder::First;
            } else if (!cursor.keyword("last")) {
                cursor.fail("expected FIRST or LAST after NULLS");
            }
        }
        cursor.expect_end();
        key.emplace_back(resolve(name.text, schema), direction, nulls);
    }
    return key;
}

std::vector<std::size_t> parse_columns(std::string_view text, const Schema& schema) {
    std::vector<std::size_t> columns;
    for (const auto item : split_list(text, "column list")) {
        columns.push_back(resolve(item, schema));
    }
    return columns;
}

std::vector<Aggregate> parse_aggregates(std::string_view text, const Schema& schema) {
    std::vector<Aggregate> aggregates;
    for (const auto item : split_list(text, "aggregate list")) {
        Cursor cursor{tokenize(item), item};
        const Token function = cursor.take();
        const auto name = lower(function.text);
        if (function.kind != TokenKind::Identifier || !cursor.symbol("(")) {
            cursor.fail("expected an aggregate such as count(*) or sum(column)");
        }
        const bool star = cursor.symbol("*");
        const Token argument = star ? Token{TokenKind::Symbol, "*"} : cursor.take();
        if (!star && argument.kind != TokenKind::Identifier) {
            cursor.fail("expected a column inside the parentheses");
        }
        if (!cursor.symbol(")")) {
            cursor.fail("missing ')'");
        }
        std::string alias = star ? name : name + "_" + argument.text;
        if (cursor.keyword("as")) {
            const Token given = cursor.take();
            if (given.kind != TokenKind::Identifier) {
                cursor.fail("expected a name after AS");
            }
            alias = given.text;
        }
        cursor.expect_end();
        if (star) {
            if (name != "count") {
                cursor.fail("only count accepts *");
            }
            aggregates.push_back(Aggregate::count_rows(alias));
            continue;
        }
        const std::size_t column = resolve(argument.text, schema);
        if (name == "count") {
            aggregates.push_back(Aggregate::count(column, alias));
        } else if (name == "sum") {
            aggregates.push_back(Aggregate::sum(column, alias));
        } else if (name == "min") {
            aggregates.push_back(Aggregate::min(column, alias));
        } else if (name == "max") {
            aggregates.push_back(Aggregate::max(column, alias));
        } else if (name == "avg") {
            aggregates.push_back(Aggregate::average(column, alias));
        } else {
            cursor.fail("unknown aggregate '" + function.text + "' (use count, sum, min, max or avg)");
        }
    }
    return aggregates;
}

}
