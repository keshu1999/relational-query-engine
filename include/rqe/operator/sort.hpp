#ifndef RQE_OPERATOR_SORT_HPP
#define RQE_OPERATOR_SORT_HPP

#include "rqe/execution/plan.hpp"
#include "rqe/grouping/group_reducer.hpp"
#include "rqe/grouping/grouping.hpp"
#include "rqe/sort/sort_key.hpp"

#include <memory>

namespace rqe {

class SortPlan final : public Plan {
public:
    SortPlan(std::unique_ptr<Plan> child, SortKey key);

    // In-sort duplicate removal or grouping: tied keys collapse during run formation and again while runs merge.
    // Runs therefore hold intermediate rows, and a batch whose collapsed result fits in memory never spills.
    SortPlan(std::unique_ptr<Plan> child, SortKey key, Grouping grouping);

    [[nodiscard]] const Schema& schema() const noexcept override;

    [[nodiscard]] std::unique_ptr<Iterator> make_iterator(
        ExecutionContext& context
    ) const override;

private:
    std::unique_ptr<Plan> child_;
    SortKey key_;
    std::shared_ptr<const GroupReducer> reducer_;
};

}

#endif
