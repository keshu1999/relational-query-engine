#ifndef RQE_SQL_OPERATORS_HPP
#define RQE_SQL_OPERATORS_HPP

#include "rqe/data/schema.hpp"
#include "rqe/execution/plan.hpp"
#include "rqe/grouping/grouping.hpp"
#include "rqe/sql/expression.hpp"

#include <cstddef>
#include <memory>
#include <vector>

namespace rqe::sql {

// Evaluates one expression per output column over each child row, numbering rows from 1 for ROWNUM.
// A NULL in a column the output schema marks non-nullable throws invalid_argument naming the column, which is how NOT NULL is enforced.
class ComputePlan final : public Plan {
public:
    ComputePlan(std::unique_ptr<Plan> child, Schema schema, std::vector<BoundPtr> expressions);

    [[nodiscard]] const Schema& schema() const noexcept override;

    [[nodiscard]] std::unique_ptr<Iterator> make_iterator(ExecutionContext& context) const override;

private:
    std::unique_ptr<Plan> child_;
    Schema schema_;
    std::vector<BoundPtr> expressions_;
};

// Input is sorted by the leading group columns followed by the DISTINCT argument.
// Repeated keys yield a typed NULL in the argument column while plain aggregates still receive every row.
class DistinctArgumentPlan final : public Plan {
public:
    DistinctArgumentPlan(std::unique_ptr<Plan> child, std::size_t argument);

    [[nodiscard]] const Schema& schema() const noexcept override;

    [[nodiscard]] std::unique_ptr<Iterator> make_iterator(ExecutionContext& context) const override;

private:
    std::unique_ptr<Plan> child_;
    std::size_t argument_;
    Schema schema_;
};

// Aggregates its whole input into one row, as SQL does without GROUP BY, so an empty input still gives COUNT 0 and NULL for the rest.
class GlobalAggregatePlan final : public Plan {
public:
    GlobalAggregatePlan(std::unique_ptr<Plan> child, std::vector<Aggregate> aggregates);

    [[nodiscard]] const Schema& schema() const noexcept override;

    [[nodiscard]] std::unique_ptr<Iterator> make_iterator(ExecutionContext& context) const override;

private:
    std::unique_ptr<Plan> child_;
    std::vector<Aggregate> aggregates_;
    Schema schema_;
};

}

#endif
