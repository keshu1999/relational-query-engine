#ifndef RQE_CONFIG_EXECUTION_DEFAULTS_HPP
#define RQE_CONFIG_EXECUTION_DEFAULTS_HPP

#include <cstddef>

namespace rqe::config {

// Generic engine default of 64 MiB; project runs use MemHierarchy.h instead.
inline constexpr std::size_t default_memory_budget_bytes = std::size_t{64} * 1024 * 1024;

}

#endif
