#ifndef RQE_PROJECT_EXECUTION_OPTIONS_HPP
#define RQE_PROJECT_EXECUTION_OPTIONS_HPP

#include "MemHierarchy.h"
#include "rqe/execution/execution_context.hpp"

#include <cstddef>

namespace rqe::project {

// SSD_PAGE_SIZE, or the default page while the header leaves it unset.
[[nodiscard]] std::size_t ssd_page_bytes() noexcept;

// Storage profiles for an opt-in execution using the two supplied device roots.
[[nodiscard]] StorageTierOptions make_storage_tiers(std::filesystem::path ssd, std::filesystem::path hdd, bool model = false);

// Options sized by MemHierarchy.h: the cache from CACHE_SIZE, the page from ssd_page_bytes(), and a budget of at most MEMORY_SIZE.
// Throws invalid_argument for a budget of 0 or above MEMORY_SIZE.
[[nodiscard]] ExecutionOptions make_execution_options(
    std::size_t memory_budget_bytes = MEMORY_SIZE
);

}

#endif
