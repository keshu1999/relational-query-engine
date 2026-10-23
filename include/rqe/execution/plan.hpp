#ifndef RQE_EXECUTION_PLAN_HPP
#define RQE_EXECUTION_PLAN_HPP

#include "rqe/execution/iterator.hpp"

#include <memory>

namespace rqe {

// Holds shared execution settings and statistics
class ExecutionContext;
class Schema;

class Plan {
    public:
        virtual ~Plan() = default;

        // Returns metadata owned by this plan
        // The reference must not outlive it.
        [[nodiscard]] virtual const Schema& schema() const noexcept = 0;

        // Returns a non-null, initially closed iterator with independent execution state.
        // It retains the data it needs and may outlive the plan.
        // The context is borrowed and must outlive the returned iterator.
        // Iterators using the same context accumulate into the same statistics.
        [[nodiscard]] virtual std::unique_ptr<Iterator> make_iterator(ExecutionContext& context) const = 0;
};

}

#endif
