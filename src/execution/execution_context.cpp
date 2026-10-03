#include "rqe/execution/execution_context.hpp"

#include <stdexcept>
#include <utility>

namespace rqe {

ExecutionContext::ExecutionContext(ExecutionOptions options) : options_(std::move(options)) {
    if (options_.memory_budget_bytes == 0) {
        throw std::invalid_argument("Execution memory budget must be greater than zero");
    }
}

const ExecutionOptions& ExecutionContext::options() const noexcept {
    return options_;
}

ExecutionStats& ExecutionContext::stats() noexcept {
    return stats_;
}

const ExecutionStats& ExecutionContext::stats() const noexcept {
    return stats_;
}

}
