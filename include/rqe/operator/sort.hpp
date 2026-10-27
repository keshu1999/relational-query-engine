#ifndef RQE_OPERATOR_SORT_HPP
#define RQE_OPERATOR_SORT_HPP

#include "rqe/execution/plan.hpp"
#include "rqe/sort/sort_key.hpp"

#include <memory>

namespace rqe {

class SortPlan final : public Plan {
public:
    SortPlan(std::unique_ptr<Plan> child, SortKey key);

    [[nodiscard]] const Schema& schema() const noexcept override;

    [[nodiscard]] std::unique_ptr<Iterator> make_iterator(
        ExecutionContext& context
    ) const override;

private:
    std::unique_ptr<Plan> child_;
    SortKey key_;
};

}

#endif
