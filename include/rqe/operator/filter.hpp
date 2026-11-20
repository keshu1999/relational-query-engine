#ifndef RQE_OPERATOR_FILTER_HPP
#define RQE_OPERATOR_FILTER_HPP

#include "rqe/data/row.hpp"
#include "rqe/data/schema.hpp"
#include "rqe/data/value.hpp"
#include "rqe/execution/plan.hpp"

#include <cstddef>
#include <functional>
#include <memory>

namespace rqe {

// A row predicate, where returning true means the row passes.
// SQL three-valued logic is the predicate's duty: an UNKNOWN outcome must return false.
using RowPredicate = std::function<bool(const Row&)>;

// SQL equality between one column and a non-NULL literal, as sorts and conditions compare values, so NaN matches NaN and -0.0 matches 0.0.
// A NULL column value never matches.
// Rejects an out-of-range column, a NULL literal, or a literal whose type differs from the column.
[[nodiscard]] RowPredicate column_equals(std::size_t column, Value literal, const Schema& schema);

// Streams the child's rows that satisfy the predicate, preserving their order.
// The predicate is copied, so iterators stay valid after the plan is destroyed.
class FilterPlan final : public Plan {
public:
    FilterPlan(std::unique_ptr<Plan> child, RowPredicate predicate);

    [[nodiscard]] const Schema& schema() const noexcept override;

    [[nodiscard]] std::unique_ptr<Iterator> make_iterator(
        ExecutionContext& context
    ) const override;

private:
    std::unique_ptr<Plan> child_;
    RowPredicate predicate_;
};

}

#endif
