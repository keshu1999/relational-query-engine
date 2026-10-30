#include "rqe/execution/memory_budget.hpp"

#include <algorithm>
#include <new>
#include <stdexcept>
#include <utility>

namespace rqe {

struct MemoryBudgetState {
    std::size_t limit;
    std::size_t used = 0;
    std::size_t peak = 0;
};

MemoryReservation::MemoryReservation(
    std::shared_ptr<MemoryBudgetState> state,
    std::size_t bytes
) noexcept : state_(std::move(state)), bytes_(bytes) { }

MemoryReservation::~MemoryReservation() {
    reset();
}

MemoryReservation::MemoryReservation(MemoryReservation&& other) noexcept
    : state_(std::move(other.state_)),
      bytes_(std::exchange(other.bytes_, 0)) { }

MemoryReservation& MemoryReservation::operator=(MemoryReservation&& other) noexcept {
    if (this != &other) {
        reset();
        state_ = std::move(other.state_);
        bytes_ = std::exchange(other.bytes_, 0);
    }
    return *this;
}

std::size_t MemoryReservation::bytes() const noexcept {
    return bytes_;
}

void MemoryReservation::reset() noexcept {
    if (state_) {
        state_->used -= bytes_;
        state_.reset();
    }
    bytes_ = 0;
}

MemoryBudget::MemoryBudget(std::size_t limit_bytes) {
    if (limit_bytes == 0) {
        throw std::invalid_argument("Execution memory budget must be greater than zero");
    }

    state_ = std::make_shared<MemoryBudgetState>(MemoryBudgetState{limit_bytes});
}

MemoryReservation MemoryBudget::reserve(std::size_t bytes) {
    if (bytes > remaining_bytes()) {
        throw std::bad_alloc{};
    }

    state_->used += bytes;
    state_->peak = std::max(state_->peak, state_->used);

    return MemoryReservation{state_, bytes};
}

std::size_t MemoryBudget::limit_bytes() const noexcept {
    return state_->limit;
}

std::size_t MemoryBudget::used_bytes() const noexcept {
    return state_->used;
}

std::size_t MemoryBudget::remaining_bytes() const noexcept {
    return state_->limit - state_->used;
}

std::size_t MemoryBudget::peak_bytes() const noexcept {
    return state_->peak;
}

}
