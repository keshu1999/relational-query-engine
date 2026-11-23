#include "rqe/execution/execution_context.hpp"

#include "rqe/storage/tier_run.hpp"

#include <stdexcept>
#include <utility>

namespace rqe {

namespace {

std::unique_ptr<ModeledDevice> make_device(const ExecutionOptions& options) {
    if (options.device_bandwidth_bytes_per_second == 0 && options.device_latency_seconds == 0) {
        return nullptr;
    }
    return std::make_unique<ModeledDevice>(options.device_latency_seconds, options.device_bandwidth_bytes_per_second);
}

}

ExecutionContext::ExecutionContext(ExecutionOptions options)
    : options_(std::move(options)),
      memory_(options_.memory_budget_bytes),
      device_(make_device(options_)) {
    if (options_.storage_tiers) {
        tiers_.reset(new StorageTiers(*this, *options_.storage_tiers));
    }
}

ExecutionContext::ExecutionContext(ExecutionOptions options, MemoryBudget& shared)
    : options_(std::move(options)),
      memory_(MemoryBudget::sharing(shared)),
      device_(make_device(options_)) {
    options_.memory_budget_bytes = memory_.limit_bytes();
    if (options_.storage_tiers) {
        tiers_.reset(new StorageTiers(*this, *options_.storage_tiers));
    }
}

ExecutionContext::~ExecutionContext() = default;

StorageTiers& ExecutionContext::storage_tiers() {
    if (!tiers_) {
        throw std::logic_error("Storage tiers are disabled");
    }
    tiers_->resolve_roots();
    return *tiers_;
}

void ExecutionContext::check_storage_cleanup() {
    if (tiers_) {
        tiers_->check_cleanup();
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
