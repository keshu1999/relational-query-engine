#include "rqe/execution/execution_context.hpp"

#include <utility>

namespace rqe {

ExecutionContext::ExecutionContext(ExecutionOptions options)
    : options_(std::move(options)),
      memory_(options_.memory_budget_bytes) {
}

const ExecutionOptions& ExecutionContext::options() const noexcept {
    return options_;
}

MemoryBudget& ExecutionContext::memory() noexcept {
    return memory_;
}

const MemoryBudget& ExecutionContext::memory() const noexcept {
    return memory_;
}

ExecutionStats& ExecutionContext::stats() noexcept {
    return stats_;
}

const ExecutionStats& ExecutionContext::stats() const noexcept {
    return stats_;
}

}
