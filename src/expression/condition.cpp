#include "rqe/expression/condition.hpp"
#include "rqe/sort/row_comparator.hpp"

#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

namespace rqe {

struct Condition::Node {
    virtual ~Node() = default;
    [[nodiscard]] virtual Truth evaluate(const Row& row) const = 0;
};

namespace {

void check_column(const Schema& schema, std::size_t column) {
    if (column >= schema.column_count()) {
        throw std::invalid_argument("Condition column index out of range: " + std::to_string(column));
    }
}

Truth holds(Comparison op, int order) {
    bool result = false;
    switch (op) {
        case Comparison::Equal: result = order == 0; break;
        case Comparison::NotEqual: result = order != 0; break;
        case Comparison::Less: result = order < 0; break;
        case Comparison::LessEqual: result = order <= 0; break;
        case Comparison::Greater: result = order > 0; break;
        case Comparison::GreaterEqual: result = order >= 0; break;
    }
    return result ? Truth::True : Truth::False;
}

// A row whose value disagrees with the schema's type would compare meaninglessly, so it is rejected.
const Value& typed_value(const Row& row, std::size_t column, DataType type) {
    const Value& value = row.value(column);
    if (value.type() != type) {
        throw std::invalid_argument("Condition row column type differs from the schema");
    }
    return value;
}

class CompareLiteral final : public Condition::Node {
public:
    CompareLiteral(std::size_t column, Comparison op, Value literal)
        : column_(column), op_(op), literal_(std::move(literal)) {}

    Truth evaluate(const Row& row) const override {
        const Value& value = typed_value(row, column_, literal_.type());
        return value.is_null() ? Truth::Unknown : holds(op_, compare_values(value, literal_));
    }

private:
    std::size_t column_;
    Comparison op_;
    Value literal_;
};

class CompareColumns final : public Condition::Node {
public:
    CompareColumns(std::size_t left, Comparison op, std::size_t right, DataType type)
        : left_(left), op_(op), right_(right), type_(type) {}

    Truth evaluate(const Row& row) const override {
        const Value& left = typed_value(row, left_, type_);
        const Value& right = typed_value(row, right_, type_);
        return left.is_null() || right.is_null() ? Truth::Unknown : holds(op_, compare_values(left, right));
    }

private:
    std::size_t left_;
    Comparison op_;
    std::size_t right_;
    DataType type_;
};

class IsNull final : public Condition::Node {
public:
    explicit IsNull(std::size_t column) : column_(column) {}

    Truth evaluate(const Row& row) const override {
        return row.value(column_).is_null() ? Truth::True : Truth::False;
    }

private:
    std::size_t column_;
};

class Contains final : public Condition::Node {
public:
    Contains(std::size_t column, std::string text) : column_(column), text_(std::move(text)) {}

    Truth evaluate(const Row& row) const override {
        const Value& value = typed_value(row, column_, DataType::String);
        if (value.is_null()) {
            return Truth::Unknown;
        }
        const auto& stored = std::get<ValueString>(value.storage());
        return std::string_view{stored.data(), stored.size()}.find(text_) != std::string_view::npos ? Truth::True
                                                                                                    : Truth::False;
    }

private:
    std::size_t column_;
    std::string text_;
};

class And final : public Condition::Node {
public:
    And(std::shared_ptr<const Node> left, std::shared_ptr<const Node> right)
        : left_(std::move(left)), right_(std::move(right)) {}

    // False wins over Unknown, so the right side is skipped once the left is False.
    Truth evaluate(const Row& row) const override {
        const Truth left = left_->evaluate(row);
        if (left == Truth::False) {
            return Truth::False;
        }
        const Truth right = right_->evaluate(row);
        if (right == Truth::False) {
            return Truth::False;
        }
        return left == Truth::True && right == Truth::True ? Truth::True : Truth::Unknown;
    }

private:
    std::shared_ptr<const Node> left_;
    std::shared_ptr<const Node> right_;
};

class Or final : public Condition::Node {
public:
    Or(std::shared_ptr<const Node> left, std::shared_ptr<const Node> right)
        : left_(std::move(left)), right_(std::move(right)) {}

    // True wins over Unknown, so the right side is skipped once the left is True.
    Truth evaluate(const Row& row) const override {
        const Truth left = left_->evaluate(row);
        if (left == Truth::True) {
            return Truth::True;
        }
        const Truth right = right_->evaluate(row);
        if (right == Truth::True) {
            return Truth::True;
        }
        return left == Truth::False && right == Truth::False ? Truth::False : Truth::Unknown;
    }

private:
    std::shared_ptr<const Node> left_;
    std::shared_ptr<const Node> right_;
};

class Not final : public Condition::Node {
public:
    explicit Not(std::shared_ptr<const Node> inner) : inner_(std::move(inner)) {}

    Truth evaluate(const Row& row) const override {
        switch (inner_->evaluate(row)) {
            case Truth::True: return Truth::False;
            case Truth::False: return Truth::True;
            case Truth::Unknown: return Truth::Unknown;
        }
        return Truth::Unknown;
    }

private:
    std::shared_ptr<const Node> inner_;
};

}

Condition::Condition(std::shared_ptr<const Node> node) : node_(std::move(node)) {}

Condition Condition::compare(const Schema& schema, std::size_t column, Comparison op, Value literal) {
    check_column(schema, column);
    if (literal.is_null()) {
        throw std::invalid_argument("Condition literal must not be NULL, so test for NULL with is_null");
    }
    if (literal.type() != schema.column(column).type) {
        throw std::invalid_argument("Condition literal type differs from the type of column " +
                                    schema.column(column).name);
    }
    return Condition{std::make_shared<const CompareLiteral>(column, op, std::move(literal))};
}

Condition Condition::compare_columns(const Schema& schema, std::size_t left, Comparison op, std::size_t right) {
    check_column(schema, left);
    check_column(schema, right);
    const auto type = schema.column(left).type;
    if (schema.column(right).type != type) {
        throw std::invalid_argument("Condition compares columns of different types: " + schema.column(left).name +
                                    " and " + schema.column(right).name);
    }
    return Condition{std::make_shared<const CompareColumns>(left, op, right, type)};
}

Condition Condition::is_null(const Schema& schema, std::size_t column) {
    check_column(schema, column);
    return Condition{std::make_shared<const IsNull>(column)};
}

Condition Condition::contains(const Schema& schema, std::size_t column, std::string text) {
    check_column(schema, column);
    if (schema.column(column).type != DataType::String) {
        throw std::invalid_argument("Condition contains needs a string column, not " + schema.column(column).name);
    }
    return Condition{std::make_shared<const Contains>(column, std::move(text))};
}

Truth Condition::evaluate(const Row& row) const {
    return node_->evaluate(row);
}

RowPredicate Condition::predicate() const {
    return [node = node_](const Row& row) { return node->evaluate(row) == Truth::True; };
}

Condition operator&&(const Condition& left, const Condition& right) {
    return Condition{std::make_shared<const And>(left.node_, right.node_)};
}

Condition operator||(const Condition& left, const Condition& right) {
    return Condition{std::make_shared<const Or>(left.node_, right.node_)};
}

Condition operator!(const Condition& condition) {
    return Condition{std::make_shared<const Not>(condition.node_)};
}

}
