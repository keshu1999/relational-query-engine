#include "rqe/project/execution_options.hpp"

#include <stdexcept>

namespace rqe::project {

ExecutionOptions make_execution_options(std::size_t memory_budget_bytes) {
    if (memory_budget_bytes == 0 || memory_budget_bytes > MEMORY_SIZE) {
        throw std::invalid_argument(
            "Project memory budget must be positive and cannot exceed MEMORY_SIZE"
        );
    }

    ExecutionOptions options;
    options.memory_budget_bytes = memory_budget_bytes;
    options.cache_bytes = CACHE_SIZE;
    options.page_bytes = SSD_PAGE_SIZE;
    return options;
}

}
