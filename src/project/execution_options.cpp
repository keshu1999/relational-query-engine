#include "rqe/project/execution_options.hpp"

#include <stdexcept>

namespace rqe::project {

// A header that has not chosen a page size yet, leaving a placeholder name, reads as 0 to the preprocessor and keeps the default page.
std::size_t ssd_page_bytes() noexcept {
#if (SSD_PAGE_SIZE + 0) > 0
    return SSD_PAGE_SIZE;
#else
    return config::default_page_bytes;
#endif
}

ExecutionOptions make_execution_options(std::size_t memory_budget_bytes) {
    if (memory_budget_bytes == 0 || memory_budget_bytes > MEMORY_SIZE) {
        throw std::invalid_argument(
            "Project memory budget must be positive and cannot exceed MEMORY_SIZE"
        );
    }

    ExecutionOptions options;
    options.memory_budget_bytes = memory_budget_bytes;
    options.cache_bytes = CACHE_SIZE;
    options.page_bytes = ssd_page_bytes();
    return options;
}

}
