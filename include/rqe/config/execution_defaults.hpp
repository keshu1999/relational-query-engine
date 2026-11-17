#ifndef RQE_CONFIG_EXECUTION_DEFAULTS_HPP
#define RQE_CONFIG_EXECUTION_DEFAULTS_HPP

#include <cstddef>

namespace rqe::config {

// Generic engine default of 64 MiB.
// The command-line driver uses MEMORY_SIZE from MemHierarchy.h instead.
inline constexpr std::size_t default_memory_budget_bytes = std::size_t{64} * 1024 * 1024;

// Generic engine default of 1 MiB for the rows a sort orders in cache before merging.
// The command-line driver uses CACHE_SIZE from MemHierarchy.h instead.
inline constexpr std::size_t default_cache_bytes = std::size_t{1024} * 1024;

}

#endif
