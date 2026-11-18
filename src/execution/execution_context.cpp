#include "rqe/execution/execution_context.hpp"

#include <utility>

namespace rqe {

ExecutionContext::ExecutionContext(ExecutionOptions options)
    : options_(std::move(options)),
      memory_(options_.memory_budget_bytes) {
    if (options_.device_bandwidth_bytes_per_second != 0 || options_.device_latency_seconds != 0) {
        device_ = std::make_unique<ModeledDevice>(options_.device_latency_seconds,
                                                  options_.device_bandwidth_bytes_per_second);
    }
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

ModeledDevice* ExecutionContext::device() const noexcept {
    return device_.get();
}

}
