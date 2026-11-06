#ifndef RQE_OPERATOR_MERGE_JOIN_HPP
#define RQE_OPERATOR_MERGE_JOIN_HPP

#include "rqe/data/schema.hpp"
#include "rqe/execution/plan.hpp"
#include "rqe/sort/sort_key.hpp"

#include <memory>

namespace rqe {

enum class MergeJoinMode {
    Inner,
    LeftOuter,
    RightOuter,
    FullOuter,
    LeftSemi,
    RightSemi,
    LeftAnti,
    RightAnti,
    Intersect,
    Union,
    Except
};

// Merges two inputs sorted on their keys, whose columns pair up in order, and rejects input that is out of order.
// Joins use SQL equality, so a NULL key never matches, and anti joins keep such rows as NOT EXISTS does.
// Join output is the left columns then the right columns, with the padded side nullable in outer joins; semi and anti joins return their own side's rows.
// Set operations use DISTINCT semantics with NULLs equal, require keys covering every column of union-compatible inputs, and return left column names.
class MergeJoinPlan final : public Plan {
public:
    MergeJoinPlan(std::unique_ptr<Plan> left, std::unique_ptr<Plan> right, SortKey left_key, SortKey right_key,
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
