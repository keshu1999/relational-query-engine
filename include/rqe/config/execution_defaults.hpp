#ifndef RQE_CONFIG_EXECUTION_DEFAULTS_HPP
#define RQE_CONFIG_EXECUTION_DEFAULTS_HPP

#include <cstddef>

namespace rqe::config {

// Generic engine default: 64 MiB. Project runs use MemHierarchy.h instead.
inline constexpr std::size_t default_memory_budget_bytes = std::size_t{64} * 1024 * 1024;

}

#endif
