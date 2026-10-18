#ifndef RQE_TESTS_COMMON_EXECUTION_HELPERS_HPP
#define RQE_TESTS_COMMON_EXECUTION_HELPERS_HPP

#include "rqe/data/row.hpp"
#include "rqe/execution/execution_context.hpp"
#include "rqe/execution/plan.hpp"

#include <stdexcept>
#include <utility>
#include <vector>

namespace rqe::test {

inline std::vector<Row> execute(const Plan& plan, ExecutionContext& context)
{
    auto iterator = plan.make_iterator(context);
    if (!iterator) {
        throw std::logic_error("Plan returned a null iterator");
    }

    std::vector<Row> rows;
    try {
        iterator->open();
        Row output;
        while (iterator->next(output)) {
            rows.push_back(std::move(output));
        }
    } catch (...) {
        // Also clean up an open() that failed after partially acquiring resources.
        // A cleanup failure must not replace the original execution exception.
        try {
            iterator->close();
        } catch (...) { }
        throw;
    }

    iterator->close();
    return rows;
}

}

#endif
