#ifndef RQE_OPERATOR_HASH_JOIN_HPP
#define RQE_OPERATOR_HASH_JOIN_HPP

#include "rqe/data/schema.hpp"
#include "rqe/execution/plan.hpp"
#include "rqe/operator/merge_join.hpp"
#include "rqe/sort/sort_key.hpp"

#include <memory>

namespace rqe {

// Joins two inputs in any order on keys whose columns pair up in order, giving the rows MergeJoinPlan gives in the same join mode, in no particular order.
// It builds a hash table on the right input and probes it with the left, and partitions that outgrow the budget move to run files by key hash and join one pair at a time.
// Each later pass builds on the smaller side under a fresh hash seed, and a partition whose rows on one side share one key joins chunk by chunk.
// Joins use SQL equality, so a NULL key never matches, and set operations are rejected because they need MergeJoinPlan.
class HashJoinPlan final : public Plan {
public:
    HashJoinPlan(std::unique_ptr<Plan> left, std::unique_ptr<Plan> right, SortKey left_key, SortKey right_key,
                 MergeJoinMode mode);

    [[nodiscard]] const Schema& schema() const noexcept override;

    [[nodiscard]] std::unique_ptr<Iterator> make_iterator(
        ExecutionContext& context
    ) const override;

    [[nodiscard]] MergeJoinMode mode() const noexcept;

private:
    std::unique_ptr<Plan> left_;
    std::unique_ptr<Plan> right_;
    SortKey left_key_;
    SortKey right_key_;
    MergeJoinMode mode_;
    Schema schema_;
};

}

#endif
