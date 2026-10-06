#ifndef RQE_OPERATOR_SCAN_HPP
#define RQE_OPERATOR_SCAN_HPP

#include "rqe/data/row.hpp"
#include "rqe/data/schema.hpp"
#include "rqe/execution/plan.hpp"

#include <memory>
#include <vector>

namespace rqe {

class ScanPlan final : public Plan {
public:
    ScanPlan(Schema schema, std::vector<Row> rows);

    [[nodiscard]] const Schema& schema() const noexcept override;
    [[nodiscard]] std::unique_ptr<Iterator> make_iterator(ExecutionContext& context) const override;

private:
    Schema schema_;
    // Plan and the iterators will share the same read-only input.
    // Another iterator will not copy the whole dataset.
    // Once the plan is destroyed, iterator still keeps the rows alives
    std::shared_ptr<const std::vector<Row>> rows_;
};

}

#endif
