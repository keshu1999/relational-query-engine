#include "rqe/sql/expression.hpp"
#include "rqe/sort/row_comparator.hpp"
#include "rqe/sql/lexer.hpp"
#include "rqe/sql/text.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cctype>
#include <charconv>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <variant>

namespace rqe::sql {

namespace {

[[noreturn]] void fail(const Expr& expr, const std::string& message) {
    throw std::invalid_argument(located(Token{TokenKind::End, "", expr.line, expr.column}, message));
}

bool numeric(DataType type) {
    return type == DataType::Int64 || type == DataType::Double;
}

bool comparable(const Bound& left, const Bound& right) {
    if (left.untyped_null || right.untyped_null) {
        return true;
    }
    return left.type == right.type || (numeric(left.type) && numeric(right.type));
}

// Whether any argument is an untyped NULL.
bool any_untyped(const std::vector<BoundPtr>& args) {
    return std::any_of(args.begin(), args.end(), [](const BoundPtr& arg) { return arg && arg->untyped_null; });
}

std::shared_ptr<Bound> make(Bound::Kind kind, DataType type, bool nullable) {
    auto bound = std::make_shared<Bound>();
    bound->kind = kind;
    bound->type = type;
    bound->nullable = nullable;
    return bound;
}

// The type several branches share: numbers widen to double, NULL fits anything, and other mixes are errors.
DataType unify(const Expr& at, const std::vector<BoundPtr>& branches, bool& untyped) {
    std::optional<DataType> type;
    for (const auto& branch : branches) {
        if (!branch || branch->untyped_null) {
            continue;
        }
        if (!type) {
            type = branch->type;
        } else if (*type != branch->type) {
            if (numeric(*type) && numeric(branch->type)) {
                type = DataType::Double;
            } else {
                fail(at, "branches mix " + sql_type_name(*type) + " and " + sql_type_name(branch->type));
            }
        }
    }
    untyped = !type.has_value();
    return type.value_or(DataType::String);
}

std::string text_of(const Value& value) {
    const auto& storage = value.storage();
    if (const auto* integer = std::get_if<std::int64_t>(&storage)) {
        return std::to_string(*integer);
    }
    if (const auto* real = std::get_if<double>(&storage)) {
        std::array<char, 64> buffer{};
        const auto result = std::to_chars(buffer.data(), buffer.data() + buffer.size(), *real);
        return std::string(buffer.data(), result.ptr);
    }
    if (const auto* flag = std::get_if<bool>(&storage)) {
        return *flag ? "true" : "false";
    }
    const auto& string = std::get<ValueString>(storage);
    return std::string(string.data(), string.size());
}

double as_double(const Value& value) {
    if (const auto* integer = std::get_if<std::int64_t>(&value.storage())) {
        return static_cast<double>(*integer);
    }
    return std::get<double>(value.storage());
}

// Compares two non-NULL values of compatible types, numbers across integer and double.
int compare(const Value& left, const Value& right) {
    if (left.type() != right.type()) {
        const double a = as_double(left);
        const double b = as_double(right);
        return a < b ? -1 : (a > b ? 1 : 0);
    }
    return compare_values(left, right);
}

std::optional<bool> truth(const Value& value) {
    if (value.is_null()) {
        return std::nullopt;
    }
    return std::get<bool>(value.storage());
}

Value boolean(std::optional<bool> value) {
    return value ? Value{*value} : Value::null(DataType::Boolean);
}

std::int64_t checked(std::int64_t a, std::int64_t b, const std::string& op) {
    std::int64_t result = 0;
    const bool overflow = op == "+" ? __builtin_add_overflow(a, b, &result)
                        : op == "-" ? __builtin_sub_overflow(a, b, &result)
                                    : __builtin_mul_overflow(a, b, &result);
    if (overflow) {
        throw std::overflow_error("integer overflow in " + std::to_string(a) + " " + op + " " + std::to_string(b));
    }
    return result;
}

Value arithmetic(const Bound& expr, const Value& left, const Value& right) {
    if (left.is_null() || right.is_null()) {
        return Value::null(expr.type);
    }
    if (expr.type == DataType::Int64) {
        const auto a = std::get<std::int64_t>(left.storage());
        const auto b = std::get<std::int64_t>(right.storage());
        if (expr.op == "/" || expr.op == "%") {
            if (b == 0) {
                return Value::null(DataType::Int64);
            }
            if (a == std::numeric_limits<std::int64_t>::min() && b == -1) {
                return expr.op == "/" ? throw std::overflow_error("integer overflow in division") : Value{std::int64_t{0}};
            }
            return Value{expr.op == "/" ? a / b : a % b};
        }
        return Value{checked(a, b, expr.op)};
    }
    const double a = as_double(left);
    const double b = as_double(right);
    if ((expr.op == "/" || expr.op == "%") && b == 0.0) {
        return Value::null(DataType::Double);
    }
    if (expr.op == "+") {
        return Value{a + b};
    }
    if (expr.op == "-") {
        return Value{a - b};
    }
    if (expr.op == "*") {
        return Value{a * b};
    }
    return Value{expr.op == "/" ? a / b : std::fmod(a, b)};
}

// SQL LIKE, where % matches any run of characters and _ any one, and the escape character makes the next one literal.
bool like(std::string_view text, std::string_view pattern, std::optional<char> escape) {
    std::size_t t = 0;
    std::size_t p = 0;
    std::size_t star_p = std::string_view::npos;
    std::size_t star_t = 0;
    while (t < text.size()) {
        if (p < pattern.size()) {
            char c = pattern[p];
            if (escape && c == *escape && p + 1 < pattern.size()) {
                if (pattern[p + 1] == text[t]) {
                    p += 2;
                    t++;
                    continue;
                }
            } else if (c == '%') {
                star_p = p++;
                star_t = t;
                continue;
            } else if (c == '_' || c == text[t]) {
                p++;
                t++;
                continue;
            }
        }
        if (star_p == std::string_view::npos) {
            return false;
        }
        p = star_p + 1;
        t = ++star_t;
    }
    while (p < pattern.size() && pattern[p] == '%') {
        p++;
    }
    return p == pattern.size();
}

class Binder {
public:
    Binder(const Scope& scope, const BindHook& hook) : scope_(scope), hook_(hook) {}

    BoundPtr bind_expression(const Expr& expr) {
        if (hook_) {
            if (auto replaced = hook_(expr)) {
                return replaced;
            }
        }
        switch (expr.kind) {
            case ExprKind::Literal:
                return literal(expr);
            case ExprKind::Column:
                return column(expr);
            case ExprKind::Rownum:
                return make(Bound::Kind::Rownum, DataType::Int64, false);
            case ExprKind::Unary:
                return unary(expr);
            case ExprKind::Binary:
                return binary(expr);
            case ExprKind::Function:
                return function(expr);
            case ExprKind::IsNull: {
                auto bound = make(Bound::Kind::IsNull, DataType::Boolean, false);
                bound->negated = expr.negated;
                bound->args.push_back(bind_expression(*expr.args[0]));
                return bound;
            }
            case ExprKind::Between:
                return between(expr);
            case ExprKind::InList:
                return in_list(expr);
            case ExprKind::Like:
                return like_expression(expr);
            case ExprKind::Case:
                return case_expression(expr);
            case ExprKind::InQuery:
            case ExprKind::Exists:
            case ExprKind::Quantified:
            case ExprKind::Subquery:
                fail(expr, "this subquery is only supported as a WHERE condition joined by AND, or as a single value");
        }
        fail(expr, "unsupported expression");
    }

private:
    BoundPtr literal(const Expr& expr) {
        auto bound = make(Bound::Kind::Literal, DataType::String, false);
        std::visit([&](const auto& value) {
            using T = std::decay_t<decltype(value)>;
            if constexpr (std::is_same_v<T, std::monostate>) {
                bound->untyped_null = true;
                bound->nullable = true;
                bound->literal = Value::null(DataType::String);
            } else if constexpr (std::is_same_v<T, std::int64_t>) {
                bound->type = DataType::Int64;
                bound->literal = Value{value};
            } else if constexpr (std::is_same_v<T, double>) {
                bound->type = DataType::Double;
                bound->literal = Value{value};
            } else if constexpr (std::is_same_v<T, bool>) {
                bound->type = DataType::Boolean;
                bound->literal = Value{value};
            } else {
                bound->literal = Value{std::string_view{value}};
            }
        }, expr.literal);
        return bound;
    }

    BoundPtr column(const Expr& expr) {
        std::optional<std::size_t> found;
        for (std::size_t i = 0; i < scope_.size(); i++) {
            const auto& candidate = scope_[i];
            if (!same_name(candidate.name, expr.name) || (!expr.table.empty() && !same_name(candidate.table, expr.table))) {
                continue;
            }
            if (found) {
                fail(expr, "column '" + expr.name + "' is ambiguous, so qualify it as table." + expr.name);
            }
            found = i;
        }
        if (!found) {
            std::string names;
            for (const auto& candidate : scope_) {
                names += (names.empty() ? "" : ", ") + (candidate.table.empty() ? "" : candidate.table + ".") +
                         candidate.name;
            }
            const std::string shown = expr.table.empty() ? expr.name : expr.table + "." + expr.name;
            fail(expr, "unknown column '" + shown + "' (columns: " + (names.empty() ? "none" : names) + ")");
        }
        auto bound = make(Bound::Kind::Column, scope_[*found].type, scope_[*found].nullable);
        bound->column = *found;
        return bound;
    }

    BoundPtr unary(const Expr& expr) {
        auto operand = bind_expression(*expr.args[0]);
        // A plus sign changes no value of any type, as in SQLite.
        if (expr.name == "+") {
            return operand;
        }
        // NOT or minus over an untyped NULL gives NULL, so it stays untyped.
        if (expr.name == "NOT") {
            require_boolean(expr, *operand);
            auto bound = make(Bound::Kind::Not, DataType::Boolean, operand->nullable);
            bound->untyped_null = operand->untyped_null;
            bound->args.push_back(std::move(operand));
            return bound;
        }
        if (!operand->untyped_null && !numeric(operand->type)) {
            fail(expr, "minus needs a number, not " + sql_type_name(operand->type));
        }
        auto bound = make(Bound::Kind::Negate, operand->untyped_null ? DataType::Int64 : operand->type, operand->nullable);
        bound->untyped_null = operand->untyped_null;
        bound->args.push_back(std::move(operand));
        return bound;
    }

    void require_boolean(const Expr& at, const Bound& operand) {
        if (!operand.untyped_null && operand.type != DataType::Boolean) {
            fail(at, "expected a condition, not a " + sql_type_name(operand.type) + " value");
        }
    }

    // An operator over an untyped NULL gives NULL, so it stays untyped, while AND and OR need both sides untyped, as FALSE AND NULL is FALSE.
    BoundPtr binary(const Expr& expr) {
        auto left = bind_expression(*expr.args[0]);
        auto right = bind_expression(*expr.args[1]);
        const bool nullable = left->nullable || right->nullable;
        const bool untyped = left->untyped_null || right->untyped_null;
        if (expr.name == "AND" || expr.name == "OR") {
            require_boolean(*expr.args[0], *left);
            require_boolean(*expr.args[1], *right);
            auto bound = make(expr.name == "AND" ? Bound::Kind::And : Bound::Kind::Or, DataType::Boolean, nullable);
            bound->untyped_null = left->untyped_null && right->untyped_null;
            bound->args = {std::move(left), std::move(right)};
            return bound;
        }
        if (expr.name == "||") {
            auto bound = make(Bound::Kind::Concat, DataType::String, nullable);
            bound->untyped_null = untyped;
            bound->args = {std::move(left), std::move(right)};
            return bound;
        }
        if (expr.name == "+" || expr.name == "-" || expr.name == "*" || expr.name == "/" || expr.name == "%") {
            for (const auto* side : {left.get(), right.get()}) {
                if (!side->untyped_null && !numeric(side->type)) {
                    fail(expr, "'" + expr.name + "' needs numbers, not " + sql_type_name(side->type));
                }
            }
            const bool real = (!left->untyped_null && left->type == DataType::Double) ||
                              (!right->untyped_null && right->type == DataType::Double);
            auto bound = make(Bound::Kind::Arithmetic, real ? DataType::Double : DataType::Int64,
                              nullable || expr.name == "/" || expr.name == "%");
            bound->op = expr.name;
            bound->untyped_null = untyped;
            bound->args = {std::move(left), std::move(right)};
            return bound;
        }
        if (!comparable(*left, *right)) {
            fail(expr, "cannot compare " + sql_type_name(left->type) + " with " + sql_type_name(right->type));
        }
        auto bound = make(Bound::Kind::Compare, DataType::Boolean, nullable);
        bound->op = expr.name;
        bound->untyped_null = untyped;
        bound->args = {std::move(left), std::move(right)};
        return bound;
    }

    BoundPtr between(const Expr& expr) {
        auto bound = make(Bound::Kind::Between, DataType::Boolean, false);
        bound->negated = expr.negated;
        for (const auto& arg : expr.args) {
            bound->args.push_back(bind_expression(*arg));
        }
        for (std::size_t i = 1; i < 3; i++) {
            if (!comparable(*bound->args[0], *bound->args[i])) {
                fail(expr, "cannot compare " + sql_type_name(bound->args[0]->type) + " with " +
                               sql_type_name(bound->args[i]->type));
            }
        }
        bound->nullable = bound->args[0]->nullable || bound->args[1]->nullable || bound->args[2]->nullable;
        // BETWEEN gives NULL when its value is an untyped NULL or both bounds are, while one NULL bound can still give FALSE.
        bound->untyped_null = bound->args[0]->untyped_null || (bound->args[1]->untyped_null && bound->args[2]->untyped_null);
        return bound;
    }

    BoundPtr in_list(const Expr& expr) {
        auto bound = make(Bound::Kind::InList, DataType::Boolean, false);
        bound->negated = expr.negated;
        for (const auto& arg : expr.args) {
            bound->args.push_back(bind_expression(*arg));
            bound->nullable = bound->nullable || bound->args.back()->nullable;
            if (!comparable(*bound->args[0], *bound->args.back())) {
                fail(*arg, "cannot compare " + sql_type_name(bound->args[0]->type) + " with " +
                               sql_type_name(bound->args.back()->type));
            }
        }
        // IN gives NULL when its value is an untyped NULL or every listed value is, while one NULL in the list can still give TRUE.
        bound->untyped_null = bound->args[0]->untyped_null ||
                              (bound->args.size() > 1 &&
                               std::all_of(bound->args.begin() + 1, bound->args.end(), [](const BoundPtr& arg) { return arg->untyped_null; }));
        return bound;
    }

    BoundPtr like_expression(const Expr& expr) {
        auto bound = make(Bound::Kind::Like, DataType::Boolean, false);
        bound->negated = expr.negated;
        for (const auto& arg : expr.args) {
            bound->args.push_back(bind_expression(*arg));
            if (!bound->args.back()->untyped_null && bound->args.back()->type != DataType::String) {
                fail(*arg, "LIKE needs text, not " + sql_type_name(bound->args.back()->type));
            }
            bound->nullable = bound->nullable || bound->args.back()->nullable;
        }
        // LIKE gives NULL when its value or its pattern is an untyped NULL.
        bound->untyped_null = bound->args[0]->untyped_null || bound->args[1]->untyped_null;
        return bound;
    }

    BoundPtr case_expression(const Expr& expr) {
        auto bound = make(Bound::Kind::Case, DataType::String, false);
        const BoundPtr operand = expr.args.front() ? bind_expression(*expr.args.front()) : nullptr;
        bound->args.push_back(operand);
        std::vector<BoundPtr> results;
        for (std::size_t i = 1; i + 1 < expr.args.size(); i += 2) {
            auto when = bind_expression(*expr.args[i]);
            if (operand) {
                if (!comparable(*operand, *when)) {
                    fail(*expr.args[i], "cannot compare " + sql_type_name(operand->type) + " with " +
                                            sql_type_name(when->type));
                }
            } else {
                require_boolean(*expr.args[i], *when);
            }
            auto then = bind_expression(*expr.args[i + 1]);
            results.push_back(then);
            bound->args.push_back(std::move(when));
            bound->args.push_back(std::move(then));
        }
        const BoundPtr otherwise = expr.args.back() ? bind_expression(*expr.args.back()) : nullptr;
        results.push_back(otherwise);
        bound->args.push_back(otherwise);
        // A CASE whose every result is untyped is always NULL, so it stays untyped too.
        bound->type = unify(expr, results, bound->untyped_null);
        bound->nullable = !otherwise;
        for (const auto& result : results) {
            bound->nullable = bound->nullable || (result && result->nullable);
        }
        return bound;
    }

    BoundPtr function(const Expr& expr) {
        if (is_aggregate_name(expr.name)) {
            fail(expr, expr.name + " is an aggregate, which is not allowed here");
        }
        auto bound = make(Bound::Kind::Function, DataType::String, false);
        bound->op = expr.name;
        for (const auto& arg : expr.args) {
            bound->args.push_back(bind_expression(*arg));
            bound->nullable = bound->nullable || bound->args.back()->nullable;
        }
        const auto arity = [&](std::size_t low, std::size_t high) {
            if (expr.star || expr.distinct || bound->args.size() < low || bound->args.size() > high) {
                fail(expr, expr.name + " takes " + std::to_string(low) +
                               (high > low ? " to " + std::to_string(high) : "") + " argument" + (high > 1 ? "s" : ""));
            }
        };
        const auto argument_type = [&](std::size_t i, auto allowed, const char* what) {
            const auto& arg = *bound->args[i];
            if (!arg.untyped_null && !allowed(arg.type)) {
                fail(*expr.args[i], expr.name + " needs " + what + ", not " + sql_type_name(arg.type));
            }
        };
        if (expr.name == "ABS") {
            arity(1, 1);
            argument_type(0, numeric, "a number");
            bound->type = bound->args[0]->untyped_null ? DataType::Int64 : bound->args[0]->type;
        } else if (expr.name == "ROUND") {
            arity(1, 2);
            argument_type(0, numeric, "a number");
            if (bound->args.size() == 2) {
                argument_type(1, [](DataType type) { return type == DataType::Int64; }, "an integer");
            }
            bound->type = DataType::Double;
        } else if (expr.name == "LOWER" || expr.name == "UPPER" || expr.name == "TRIM") {
            arity(1, 1);
            argument_type(0, [](DataType type) { return type == DataType::String; }, "text");
        } else if (expr.name == "LENGTH") {
            arity(1, 1);
            argument_type(0, [](DataType type) { return type == DataType::String; }, "text");
            bound->type = DataType::Int64;
        } else if (expr.name == "COALESCE") {
            arity(1, 64);
            bound->type = unify(expr, bound->args, bound->untyped_null);
            bound->nullable = true;
            for (const auto& arg : bound->args) {
                bound->nullable = bound->nullable && arg->nullable;
            }
        } else if (expr.name == "NULLIF") {
            arity(2, 2);
            if (!comparable(*bound->args[0], *bound->args[1])) {
                fail(expr, "NULLIF cannot compare " + sql_type_name(bound->args[0]->type) + " with " +
                               sql_type_name(bound->args[1]->type));
            }
            bound->type = bound->args[0]->type;
            bound->untyped_null = bound->args[0]->untyped_null;
            bound->nullable = true;
        } else {
            fail(expr, "unknown function " + expr.name +
                           " (functions: ABS, ROUND, LOWER, UPPER, TRIM, LENGTH, COALESCE, NULLIF, and the aggregates)");
        }
        // Every other function gives NULL for an untyped NULL argument, so it stays untyped.
        if (expr.name != "COALESCE" && expr.name != "NULLIF") {
            bound->untyped_null = any_untyped(bound->args);
        }
        return bound;
    }

    const Scope& scope_;
    const BindHook& hook_;
};

Value function(const Bound& expr, const Row& row, EvalContext& context) {
    std::vector<Value> args;
    for (const auto& arg : expr.args) {
        args.push_back(evaluate(*arg, row, context));
    }
    if (expr.op == "COALESCE") {
        for (const auto& arg : args) {
            if (!arg.is_null()) {
                return coerce(arg, expr.type, context.memory);
            }
        }
        return Value::null(expr.type);
    }
    if (expr.op == "NULLIF") {
        if (!args[0].is_null() && !args[1].is_null() && compare(args[0], args[1]) == 0) {
            return Value::null(expr.type);
        }
        return coerce(args[0], expr.type, context.memory);
    }
    for (const auto& arg : args) {
        if (arg.is_null()) {
            return Value::null(expr.type);
        }
    }
    if (expr.op == "ABS") {
        if (expr.type == DataType::Int64) {
            const auto value = std::get<std::int64_t>(args[0].storage());
            if (value == std::numeric_limits<std::int64_t>::min()) {
                throw std::overflow_error("integer overflow in ABS");
            }
            return Value{value < 0 ? -value : value};
        }
        return Value{std::fabs(as_double(args[0]))};
    }
    if (expr.op == "ROUND") {
        const double scale = args.size() == 2 ? std::pow(10.0, static_cast<double>(std::get<std::int64_t>(args[1].storage())))
                                              : 1.0;
        // Adding zero turns the -0 that rounding a small negative number gives into 0.
        return Value{std::round(as_double(args[0]) * scale) / scale + 0.0};
    }
    std::string text = text_of(args[0]);
    if (expr.op == "LENGTH") {
        return Value{static_cast<std::int64_t>(text.size())};
    }
    if (expr.op == "TRIM") {
        const auto begin = text.find_first_not_of(' ');
        text = begin == std::string::npos ? "" : text.substr(begin, text.find_last_not_of(' ') - begin + 1);
    } else {
        for (char& c : text) {
            c = static_cast<char>(expr.op == "LOWER" ? std::tolower(static_cast<unsigned char>(c))
                                                     : std::toupper(static_cast<unsigned char>(c)));
        }
    }
    return Value{text, context.memory};
}

}

BoundPtr bind_expression(const Expr& expr, const Scope& scope, const BindHook& hook) {
    return Binder{scope, hook}.bind_expression(expr);
}

BoundPtr bind_literal(Value value) {
    auto bound = make(Bound::Kind::Literal, value.type(), value.is_null());
    bound->literal = std::move(value);
    return bound;
}

BoundPtr bind_untyped_null() {
    auto bound = make(Bound::Kind::Literal, DataType::String, true);
    bound->untyped_null = true;
    bound->literal = Value::null(DataType::String);
    return bound;
}

BoundPtr bind_column(std::size_t index, DataType type, bool nullable) {
    auto bound = make(Bound::Kind::Column, type, nullable);
    bound->column = index;
    return bound;
}

namespace {

// Two literals match only as one value of one type, and doubles bit for bit, so 0.0 and -0.0, which print differently, stay apart.
bool same_literal(const Value& left, const Value& right) {
    if (left.type() != right.type() || left.is_null() != right.is_null()) {
        return false;
    }
    if (left.is_null()) {
        return true;
    }
    if (left.type() == DataType::Double) {
        const double a = std::get<double>(left.storage());
        const double b = std::get<double>(right.storage());
        return std::bit_cast<std::uint64_t>(a) == std::bit_cast<std::uint64_t>(b);
    }
    return compare_values(left, right) == 0;
}

}

bool same_bound(const Bound& left, const Bound& right) {
    if (left.kind != right.kind || left.type != right.type || left.nullable != right.nullable || left.untyped_null != right.untyped_null ||
        left.column != right.column || left.negated != right.negated || left.op != right.op ||
        left.literal.has_value() != right.literal.has_value() || left.args.size() != right.args.size()) {
        return false;
    }
    if (left.literal && !same_literal(*left.literal, *right.literal)) {
        return false;
    }
    // A CASE without an operand or an ELSE holds an empty argument, which matches only another empty one.
    for (std::size_t i = 0; i < left.args.size(); i++) {
        const Bound* a = left.args[i].get();
        const Bound* b = right.args[i].get();
        if (a == nullptr || b == nullptr ? a != b : !same_bound(*a, *b)) {
            return false;
        }
    }
    return true;
}

std::string display_text(const Value& value) {
    return value.is_null() ? "NULL" : text_of(value);
}

Value evaluate(const Bound& expr, const Row& row, EvalContext& context) {
    switch (expr.kind) {
        case Bound::Kind::Literal:
            return expr.untyped_null ? Value::null(expr.type) : expr.literal->clone(context.memory);
        case Bound::Kind::Column:
            return row.value(expr.column).clone(context.memory);
        case Bound::Kind::Rownum:
            return Value{context.rownum};
        case Bound::Kind::Not: {
            const auto value = truth(evaluate(*expr.args[0], row, context));
            return boolean(value ? std::optional<bool>{!*value} : std::nullopt);
        }
        case Bound::Kind::Negate: {
            const Value value = evaluate(*expr.args[0], row, context);
            if (value.is_null()) {
                return Value::null(expr.type);
            }
            if (expr.type == DataType::Double) {
                return Value{-as_double(value)};
            }
            return Value{checked(0, std::get<std::int64_t>(value.storage()), "-")};
        }
        case Bound::Kind::And:
        case Bound::Kind::Or: {
            const bool is_and = expr.kind == Bound::Kind::And;
            const auto left = truth(evaluate(*expr.args[0], row, context));
            if (left && *left != is_and) {
                return Value{!is_and};
            }
            const auto right = truth(evaluate(*expr.args[1], row, context));
            if (right && *right != is_and) {
                return Value{!is_and};
            }
            return left && right ? Value{is_and} : Value::null(DataType::Boolean);
        }
        case Bound::Kind::Arithmetic:
            return arithmetic(expr, evaluate(*expr.args[0], row, context), evaluate(*expr.args[1], row, context));
        case Bound::Kind::Concat: {
            const Value left = evaluate(*expr.args[0], row, context);
            const Value right = evaluate(*expr.args[1], row, context);
            if (left.is_null() || right.is_null()) {
                return Value::null(DataType::String);
            }
            return Value{text_of(left) + text_of(right), context.memory};
        }
        case Bound::Kind::Compare: {
            const Value left = evaluate(*expr.args[0], row, context);
            const Value right = evaluate(*expr.args[1], row, context);
            if (left.is_null() || right.is_null()) {
                return Value::null(DataType::Boolean);
            }
            const int order = compare(left, right);
            const std::string& op = expr.op;
            return Value{op == "=" ? order == 0 : op == "<>" ? order != 0 : op == "<" ? order < 0
                         : op == "<=" ? order <= 0 : op == ">" ? order > 0 : order >= 0};
        }
        case Bound::Kind::IsNull:
            return Value{evaluate(*expr.args[0], row, context).is_null() != expr.negated};
        case Bound::Kind::Between: {
            const Value value = evaluate(*expr.args[0], row, context);
            const Value low = evaluate(*expr.args[1], row, context);
            const Value high = evaluate(*expr.args[2], row, context);
            const std::optional<bool> above = value.is_null() || low.is_null() ? std::nullopt
                                                                               : std::optional{compare(value, low) >= 0};
            const std::optional<bool> below = value.is_null() || high.is_null() ? std::nullopt
                                                                                : std::optional{compare(value, high) <= 0};
            std::optional<bool> inside;
            if ((above && !*above) || (below && !*below)) {
                inside = false;
            } else if (above && below) {
                inside = true;
            }
            return boolean(inside && expr.negated ? std::optional{!*inside} : inside);
        }
        case Bound::Kind::InList: {
            // An empty list, as a subquery without rows gives, holds nothing, so IN is FALSE and NOT IN TRUE even for NULL.
            if (expr.args.size() == 1) {
                return Value{expr.negated};
            }
            const Value value = evaluate(*expr.args[0], row, context);
            if (value.is_null()) {
                return Value::null(DataType::Boolean);
            }
            bool unknown = false;
            for (std::size_t i = 1; i < expr.args.size(); i++) {
                const Value item = evaluate(*expr.args[i], row, context);
                if (item.is_null()) {
                    unknown = true;
                } else if (compare(value, item) == 0) {
                    return Value{!expr.negated};
                }
            }
            return unknown ? Value::null(DataType::Boolean) : Value{expr.negated};
        }
        case Bound::Kind::Like: {
            const Value text = evaluate(*expr.args[0], row, context);
            const Value pattern = evaluate(*expr.args[1], row, context);
            std::optional<char> escape;
            if (expr.args.size() == 3) {
                const Value escape_value = evaluate(*expr.args[2], row, context);
                const std::string escape_text = escape_value.is_null() ? "" : text_of(escape_value);
                if (escape_text.size() != 1) {
                    throw std::invalid_argument("LIKE ESCAPE needs exactly one character");
                }
                escape = escape_text[0];
            }
            if (text.is_null() || pattern.is_null()) {
                return Value::null(DataType::Boolean);
            }
            return Value{like(text_of(text), text_of(pattern), escape) != expr.negated};
        }
        case Bound::Kind::Case: {
            const Value operand = expr.args[0] ? evaluate(*expr.args[0], row, context) : Value::null(DataType::Boolean);
            for (std::size_t i = 1; i + 2 < expr.args.size(); i += 2) {
                const Value when = evaluate(*expr.args[i], row, context);
                const bool hit = expr.args[0] ? !operand.is_null() && !when.is_null() && compare(operand, when) == 0
                                              : is_true(when);
                if (hit) {
                    return coerce(evaluate(*expr.args[i + 1], row, context), expr.type, context.memory);
                }
            }
            return expr.args.back() ? coerce(evaluate(*expr.args.back(), row, context), expr.type, context.memory)
                                    : Value::null(expr.type);
        }
        case Bound::Kind::Function:
            return function(expr, row, context);
    }
    throw std::logic_error("unknown bound expression");
}

bool is_true(const Value& value) {
    return !value.is_null() && value.type() == DataType::Boolean && std::get<bool>(value.storage());
}

Value coerce(const Value& value, DataType type, MemoryBudget& memory) {
    if (value.is_null()) {
        return Value::null(type);
    }
    if (value.type() == type) {
        return value.clone(memory);
    }
    if (type == DataType::Double && value.type() == DataType::Int64) {
        return Value{static_cast<double>(std::get<std::int64_t>(value.storage()))};
    }
    throw std::invalid_argument("a " + sql_type_name(value.type()) + " value cannot be stored as " + sql_type_name(type));
}

bool assignable(DataType from, DataType to) noexcept {
    return from == to || (from == DataType::Int64 && to == DataType::Double);
}

namespace {

std::string render(const Expr& expr);
std::string encode(const Expr& expr, const ColumnPosition* position, bool keep_plus);

// Quotes an identifier as SQL would, so a name that spells out syntax can never read as that syntax.
std::string quoted_identifier(const std::string& name) {
    std::string text = "\"";
    for (const char c : name) {
        text += c == '"' ? std::string{"\"\""} : std::string(1, c);
    }
    return text + "\"";
}

// A literal with its type and exact value, so 2 and 2.0 and '2' never match and a double keeps every bit.
std::string literal_identity(const Literal& literal) {
    return std::visit([](const auto& value) -> std::string {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, std::monostate>) {
            return "null";
        } else if constexpr (std::is_same_v<T, std::int64_t>) {
            return "i" + std::to_string(value);
        } else if constexpr (std::is_same_v<T, double>) {
            std::array<char, 64> digits{};
            const auto end = std::to_chars(digits.data(), digits.data() + digits.size(), value, std::chars_format::hex).ptr;
            return "d" + std::string(digits.data(), end);
        } else if constexpr (std::is_same_v<T, bool>) {
            return value ? "true" : "false";
        } else {
            return "s" + std::to_string(value.size()) + ":" + value;
        }
    }, literal);
}

// A subquery's full text in parentheses, so two different subqueries never share a canonical form.
std::string query_text(const Query& query, bool exact) {
    static constexpr const char* joins[] = {" JOIN ", " LEFT JOIN ", " RIGHT JOIN ", " FULL JOIN ", ", "};
    static constexpr const char* operations[] = {" UNION ", " UNION ALL ", " INTERSECT ", " EXCEPT "};
    const auto name = [exact](const std::string& text) { return exact ? quoted_identifier(text) : text; };
    const auto table = [&](const TableRef& ref) { return ref.alias.empty() ? name(ref.name) : name(ref.name) + " " + name(ref.alias); };
    // The exact form keeps every plus sign, since inside a subquery +k can name another column than k.
    const auto expression = [exact](const Expr& expr) { return exact ? encode(expr, nullptr, true) : render(expr); };
    std::string text = "(";
    for (std::size_t c = 0; c < query.cores.size(); c++) {
        const SelectCore& core = query.cores[c];
        text += c ? operations[static_cast<int>(query.ops[c - 1])] : "";
        text += core.distinct ? "SELECT DISTINCT " : "SELECT ";
        for (std::size_t i = 0; i < core.items.size(); i++) {
            const SelectItem& item = core.items[i];
            text += i ? ", " : "";
            text += item.star ? (item.star_table.empty() ? "*" : name(item.star_table) + ".*") : expression(*item.expr);
            text += item.alias.empty() ? "" : " AS " + name(item.alias);
        }
        if (core.from) {
            text += " FROM " + table(*core.from);
        }
        for (const auto& join : core.joins) {
            text += joins[static_cast<int>(join.type)] + table(join.table) + (join.on ? " ON " + expression(*join.on) : "");
        }
        text += core.where ? " WHERE " + expression(*core.where) : "";
        for (std::size_t i = 0; i < core.group_by.size(); i++) {
            text += (i ? ", " : " GROUP BY ") + expression(*core.group_by[i]);
        }
        text += core.having ? " HAVING " + expression(*core.having) : "";
    }
    for (std::size_t i = 0; i < query.order_by.size(); i++) {
        const OrderItem& item = query.order_by[i];
        text += (i ? ", " : " ORDER BY ") + expression(*item.expr) + (item.descending ? " DESC" : "");
        if (item.nulls_first) {
            text += *item.nulls_first ? " NULLS FIRST" : " NULLS LAST";
        }
    }
    text += query.limit ? " LIMIT " + std::to_string(*query.limit) : "";
    text += query.offset ? " OFFSET " + std::to_string(*query.offset) : "";
    return text + ")";
}

// Renders an expression as readable text, which names computed columns but may spell two different expressions alike.
std::string render(const Expr& expr) {
    switch (expr.kind) {
        case ExprKind::Literal:
            return std::visit([](const auto& value) -> std::string {
                using T = std::decay_t<decltype(value)>;
                if constexpr (std::is_same_v<T, std::monostate>) {
                    return "NULL";
                } else if constexpr (std::is_same_v<T, std::int64_t>) {
                    return std::to_string(value);
                } else if constexpr (std::is_same_v<T, double>) {
                    // A whole double keeps a decimal point, so 2.0 never matches the integer 2.
                    std::string text = text_of(Value{value});
                    if (text.find_first_of(".eEni") == std::string::npos) {
                        text += ".0";
                    }
                    return text;
                } else if constexpr (std::is_same_v<T, bool>) {
                    return value ? "TRUE" : "FALSE";
                } else {
                    std::string quoted = "'";
                    for (char c : value) {
                        quoted += c == '\'' ? std::string{"''"} : std::string(1, c);
                    }
                    return quoted + "'";
                }
            }, expr.literal);
        case ExprKind::Column:
            return expr.table.empty() ? expr.name : expr.table + "." + expr.name;
        case ExprKind::Rownum:
            return "ROWNUM";
        case ExprKind::Unary:
            return (expr.name == "NOT" ? "NOT " : expr.name) + render(*expr.args[0]);
        case ExprKind::Binary:
            return "(" + render(*expr.args[0]) + " " + expr.name + " " + render(*expr.args[1]) + ")";
        case ExprKind::Function: {
            std::string text = expr.name + "(" + (expr.distinct ? "DISTINCT " : "") + (expr.star ? "*" : "");
            for (std::size_t i = 0; i < expr.args.size(); i++) {
                text += (i ? ", " : "") + render(*expr.args[i]);
            }
            return text + ")";
        }
        case ExprKind::IsNull:
            return render(*expr.args[0]) + (expr.negated ? " IS NOT NULL" : " IS NULL");
        case ExprKind::Between:
            return render(*expr.args[0]) + (expr.negated ? " NOT" : "") + " BETWEEN " + render(*expr.args[1]) +
                   " AND " + render(*expr.args[2]);
        case ExprKind::InList: {
            std::string text = render(*expr.args[0]) + (expr.negated ? " NOT IN (" : " IN (");
            for (std::size_t i = 1; i < expr.args.size(); i++) {
                text += (i > 1 ? ", " : "") + render(*expr.args[i]);
            }
            return text + ")";
        }
        case ExprKind::Like:
            return render(*expr.args[0]) + (expr.negated ? " NOT LIKE " : " LIKE ") + render(*expr.args[1]) +
                   (expr.args.size() > 2 ? " ESCAPE " + render(*expr.args[2]) : "");
        case ExprKind::Case: {
            std::string text = "CASE";
            if (expr.args[0]) {
                text += " " + render(*expr.args[0]);
            }
            for (std::size_t i = 1; i + 2 < expr.args.size(); i += 2) {
                text += " WHEN " + render(*expr.args[i]) + " THEN " + render(*expr.args[i + 1]);
            }
            if (expr.args.back()) {
                text += " ELSE " + render(*expr.args.back());
            }
            return text + " END";
        }
        case ExprKind::InQuery:
            return render(*expr.args[0]) + (expr.negated ? " NOT IN " : " IN ") + query_text(*expr.query, false);
        case ExprKind::Exists:
            return std::string{expr.negated ? "NOT EXISTS " : "EXISTS "} + query_text(*expr.query, false);
        case ExprKind::Quantified:
            return render(*expr.args[0]) + " " + expr.name + (expr.all ? " ALL " : " ANY ") + query_text(*expr.query, false);
        case ExprKind::Subquery:
            return query_text(*expr.query, false);
    }
    return "?";
}

}

std::string canonical(const Expr& expr) {
    return render(expr);
}

namespace {

// Encodes the tree node by node, and with a position, a column by where it reads or else by its lower-cased spelling.
std::string encode(const Expr& expr, const ColumnPosition* position, bool keep_plus) {
    // A plus sign is left out, since +k means k everywhere except as an ORDER BY name.
    if (!keep_plus && expr.kind == ExprKind::Unary && expr.name == "+") {
        return encode(*expr.args[0], position, false);
    }
    if (position && expr.kind == ExprKind::Column) {
        if (const std::optional<std::size_t> found = (*position)(expr)) {
            return "[column " + std::to_string(*found) + "]";
        }
        return "[column " + quoted_identifier(lower_case(expr.table)) + " " + quoted_identifier(lower_case(expr.name)) + "]";
    }
    std::string text = "[" + std::to_string(static_cast<int>(expr.kind)) + " " + literal_identity(expr.literal) + " " +
                       quoted_identifier(expr.table) + " " + quoted_identifier(expr.name) + " " + (expr.negated ? "n" : "-") +
                       (expr.distinct ? "d" : "-") + (expr.star ? "s" : "-") + (expr.all ? "a" : "-");
    for (const auto& arg : expr.args) {
        text += arg ? " " + encode(*arg, position, keep_plus) : std::string{" _"};
    }
    if (expr.query) {
        text += " " + query_text(*expr.query, true);
    }
    return text + "]";
}

}

const Expr& without_plus(const Expr& expr) noexcept {
    const Expr* inner = &expr;
    while (inner->kind == ExprKind::Unary && inner->name == "+") {
        inner = inner->args[0].get();
    }
    return *inner;
}

std::string identity(const Expr& expr) {
    return encode(expr, nullptr, false);
}

std::string identity(const Expr& expr, const ColumnPosition& position) {
    return encode(expr, &position, false);
}

std::string sql_type_name(DataType type) {
    switch (type) {
        case DataType::Int64:
            return "INTEGER";
        case DataType::Double:
            return "DOUBLE";
        case DataType::Boolean:
            return "BOOLEAN";
        case DataType::String:
            return "TEXT";
    }
    return "?";
}

bool is_aggregate_name(const std::string& name) {
    return name == "COUNT" || name == "SUM" || name == "MIN" || name == "MAX" || name == "AVG";
}

bool has_aggregate(const Expr& expr) {
    if (expr.kind == ExprKind::Function && is_aggregate_name(expr.name)) {
        return true;
    }
    for (const auto& arg : expr.args) {
        if (arg && has_aggregate(*arg)) {
            return true;
        }
    }
    return false;
}

bool has_subquery(const Expr& expr) {
    if (expr.query) {
        return true;
    }
    for (const auto& arg : expr.args) {
        if (arg && has_subquery(*arg)) {
            return true;
        }
    }
    return false;
}

}
