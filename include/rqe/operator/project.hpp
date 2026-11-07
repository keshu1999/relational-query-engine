#ifndef RQE_OPERATOR_PROJECT_HPP
#define RQE_OPERATOR_PROJECT_HPP

#include "rqe/data/schema.hpp"
#include "rqe/execution/plan.hpp"

#include <cstddef>
#include <memory>
#include <vector>

namespace rqe {

// Streams each child row restricted to the chosen columns in the given order, where a column may appear more than once.
class ProjectPlan final : public Plan {
public:
    // Throws invalid_argument for an empty column list or an out-of-range column.
    ProjectPlan(std::unique_ptr<Plan> child, std::vector<std::size_t> columns);

    [[nodiscard]] const Schema& schema() const noexcept override;

    [[nodiscard]] std::unique_ptr<Iterator> make_iterator(ExecutionContext& context) const override;

    [[nodiscard]] const std::vector<std::size_t>& columns() const noexcept;

private:
    std::unique_ptr<Plan> child_;
    std::vector<std::size_t> columns_;
    Schema schema_;
};

}

#endif
