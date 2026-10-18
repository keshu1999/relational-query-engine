#ifndef RQE_OPERATOR_GENERATED_SCAN_HPP
#define RQE_OPERATOR_GENERATED_SCAN_HPP

#include "rqe/data/schema.hpp"
#include "rqe/execution/plan.hpp"

#include <cstddef>
#include <memory>

namespace rqe {

class GeneratedScanPlan final : public Plan {
    public:
        GeneratedScanPlan(Schema schema, std::size_t row_count);

        [[nodiscard]] const Schema& schema() const noexcept override;

        [[nodiscard]] std::unique_ptr<Iterator> make_iterator(ExecutionContext& context) const override;

    private:
        Schema schema_;
        std::size_t row_count_;
};

}

#endif
