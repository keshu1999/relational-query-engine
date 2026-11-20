#ifndef RQE_OPERATOR_MERGE_JOIN_HPP
#define RQE_OPERATOR_MERGE_JOIN_HPP

#include "rqe/data/row.hpp"
#include "rqe/data/schema.hpp"
#include "rqe/execution/memory_budget.hpp"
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

// Whether a mode pairs matching rows, as the inner and outer joins do.
[[nodiscard]] constexpr bool forms_pairs(MergeJoinMode mode) noexcept {
    return mode == MergeJoinMode::Inner || mode == MergeJoinMode::LeftOuter || mode == MergeJoinMode::RightOuter ||
           mode == MergeJoinMode::FullOuter;
}

// Whether a mode is a set operation, which compares whole rows with NULLs equal.
[[nodiscard]] constexpr bool is_set_operation(MergeJoinMode mode) noexcept {
    return mode == MergeJoinMode::Intersect || mode == MergeJoinMode::Union || mode == MergeJoinMode::Except;
}

// Whether an outer join keeps the left or the right input's unmatched rows, padded with NULLs.
[[nodiscard]] constexpr bool keeps_unmatched_left(MergeJoinMode mode) noexcept {
    return mode == MergeJoinMode::LeftOuter || mode == MergeJoinMode::FullOuter;
}

[[nodiscard]] constexpr bool keeps_unmatched_right(MergeJoinMode mode) noexcept {
    return mode == MergeJoinMode::RightOuter || mode == MergeJoinMode::FullOuter;
}

// The output schema of a join mode, shared by MergeJoinPlan and HashJoinPlan.
// It holds the left columns then the right ones, with the padded side nullable in outer joins, or one side's own schema in semi and anti joins.
// Throws invalid_argument for a set operation, whose schema MergeJoinPlan derives from its keys.
[[nodiscard]] Schema join_schema(const Schema& left, const Schema& right, MergeJoinMode mode);

// A joined row holding copies of both rows' values, charged to memory.
[[nodiscard]] Row joined_row(const Row& left, const Row& right, MemoryBudget& memory);

// An unmatched row of one side, kept whole and padded with NULLs in the other side's columns.
[[nodiscard]] Row pad_right(Row left, const Schema& right);
[[nodiscard]] Row pad_left(const Schema& left, Row right, MemoryBudget& memory);

// Merges two inputs sorted on their keys, whose columns pair up in order, and rejects input that is out of order.
// Joins use SQL equality, so a NULL key never matches, and anti joins keep such rows as NOT EXISTS does.
// Join output is the left columns then the right columns (the padded side nullable in outer joins), and semi and anti joins return their own side's rows.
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
