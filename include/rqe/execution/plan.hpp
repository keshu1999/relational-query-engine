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

        [[nodiscard]] virtual const Schema& schema() const noexcept = 0;
        [[nodiscard]] virtual std::unique_ptr<Iterator> make_iterator(ExecutionContext& context) const = 0;
};

}

#endif
