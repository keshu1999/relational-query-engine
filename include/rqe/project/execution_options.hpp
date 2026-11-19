#ifndef RQE_PROJECT_EXECUTION_OPTIONS_HPP
#define RQE_PROJECT_EXECUTION_OPTIONS_HPP

#include "MemHierarchy.h"
#include "rqe/execution/execution_context.hpp"

#include <cstddef>

namespace rqe::project {

// Options sized by MemHierarchy.h: the cache from CACHE_SIZE, the page from SSD_PAGE_SIZE, and a budget of at most MEMORY_SIZE.
// Throws invalid_argument for a budget of 0 or above MEMORY_SIZE.
[[nodiscard]] ExecutionOptions make_execution_options(
    std::size_t memory_budget_bytes = MEMORY_SIZE
);

}

#endif
