#ifndef RQE_OPERATOR_IN_STREAM_HPP
#define RQE_OPERATOR_IN_STREAM_HPP

#include "rqe/execution/plan.hpp"
#include "rqe/grouping/group_reducer.hpp"
#include "rqe/grouping/grouping.hpp"
#include "rqe/sort/sort_key.hpp"

#include <memory>

namespace rqe {

// Duplicate removal or grouping over input already sorted on the key, holding one group at a time.
// Each run of tied keys becomes one output row, emitted as soon as the next key differs.
// Input out of order on the key throws logic_error, because InStream would otherwise split a group.
class InStreamPlan final : public Plan {
public:
    InStreamPlan(std::unique_ptr<Plan> child, SortKey key, Grouping grouping);

    [[nodiscard]] const Schema& schema() const noexcept override;

    [[nodiscard]] std::unique_ptr<Iterator> make_iterator(
        ExecutionContext& context
    ) const override;

private:
    std::unique_ptr<Plan> child_;
    std::shared_ptr<const GroupReducer> reducer_;
};

}

#endif
