#ifndef RQE_PROJECT_EXECUTION_OPTIONS_HPP
#define RQE_PROJECT_EXECUTION_OPTIONS_HPP

#include "MemHierarchy.h"
#include "rqe/execution/execution_context.hpp"

#include <cstddef>

namespace rqe::project {

[[nodiscard]] ExecutionOptions make_execution_options(
    std::size_t memory_budget_bytes = MEMORY_SIZE
);

}

#endif
