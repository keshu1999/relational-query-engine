#ifndef RQE_EXPRESSION_CONDITION_HPP
#define RQE_EXPRESSION_CONDITION_HPP

#include "rqe/data/row.hpp"
#include "rqe/data/schema.hpp"
#include "rqe/data/value.hpp"
#include "rqe/operator/filter.hpp"

#include <cstddef>
#include <memory>
#include <string>

namespace rqe {

// SQL's three truth values, where any comparison with NULL is Unknown.
enum class Truth {
    False,
    True,
    Unknown
};

enum class Comparison {
    Equal,
    NotEqual,
    Less,
    LessEqual,
    Greater,
    GreaterEqual
};

// A typed condition over the rows of one schema, evaluated with SQL three-valued logic.
// Comparisons order values as the sort does, so NaN sorts after every number and equals itself.
// Conditions are immutable and cheap to copy, and AND, OR and NOT build new ones.
class Condition {
public:
    // Compares a column with a non-NULL literal of the column's type.
    [[nodiscard]] static Condition compare(const Schema& schema, std::size_t column, Comparison op, Value literal);

    // Compares two columns of the same type.
    [[nodiscard]] static Condition compare_columns(const Schema& schema, std::size_t left, Comparison op,
                                                   std::size_t right);

    // True for a NULL value and False otherwise, never Unknown.
    [[nodiscard]] static Condition is_null(const Schema& schema, std::size_t column);

    // Whether a string column holds the text anywhere in its value, which an empty text always matches, and Unknown for NULL.
    [[nodiscard]] static Condition contains(const Schema& schema, std::size_t column, std::string text);

    [[nodiscard]] Truth evaluate(const Row& row) const;

    // Passes only the rows for which the condition is True, as SQL WHERE does.
    [[nodiscard]] RowPredicate predicate() const;

    friend Condition operator&&(const Condition& left, const Condition& right);
    friend Condition operator||(const Condition& left, const Condition& right);
    friend Condition operator!(const Condition& condition);

    // The expression tree's node type, public only so the node classes in condition.cpp can derive from it.
    struct Node;

private:
    explicit Condition(std::shared_ptr<const Node> node);

    std::shared_ptr<const Node> node_;
};

}

#endif
