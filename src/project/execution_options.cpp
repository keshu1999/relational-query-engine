#include "rqe/project/execution_options.hpp"

#include <stdexcept>
#include <utility>

namespace rqe::project {

// A header that has not chosen a page size yet, leaving a placeholder name, reads as 0 to the preprocessor and keeps the default page.
std::size_t ssd_page_bytes() noexcept {
#if (SSD_PAGE_SIZE + 0) > 0
    return SSD_PAGE_SIZE;
#else
    return config::default_page_bytes;
#endif
}

StorageTierOptions make_storage_tiers(std::filesystem::path ssd, std::filesystem::path hdd, bool model) {
#if (HDD_PAGE_SIZE + 0) > 0
    constexpr auto hdd_page_bytes = HDD_PAGE_SIZE;
#else
    constexpr auto hdd_page_bytes = config::default_page_bytes;
#endif
    return {{std::move(ssd), SSD_SIZE, ssd_page_bytes(), model ? SSD_LATENCY : 0.0, model ? SSD_BANDWIDTH : 0.0},
            {std::move(hdd), HDD_SIZE, hdd_page_bytes, model ? HDD_LATENCY : 0.0, model ? HDD_BANDWIDTH : 0.0}};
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
