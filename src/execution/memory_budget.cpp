#include "rqe/execution/memory_budget.hpp"

#include <algorithm>
#include <limits>
#include <new>
#include <stdexcept>
#include <utility>

namespace rqe {

struct MemoryBudgetState {
    std::size_t limit;
    std::size_t used = 0;
    std::size_t peak = 0;
};

namespace {

struct AllocationHeader {
    MemoryReservation reservation;
};

std::size_t allocation_header_size(std::size_t alignment) noexcept {
    const auto padding =
        (alignment - sizeof(AllocationHeader) % alignment) % alignment;

    return sizeof(AllocationHeader) + padding;
}

}

MemoryReservation::MemoryReservation(
    std::shared_ptr<MemoryBudgetState> state,
    std::size_t bytes
) noexcept : state_(std::move(state)), bytes_(bytes) {}

MemoryReservation::~MemoryReservation() {
    reset();
}

MemoryReservation::MemoryReservation(MemoryReservation&& other) noexcept
    : state_(std::move(other.state_)),
      bytes_(std::exchange(other.bytes_, 0)) {}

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

MemoryBudget::MemoryBudget(std::shared_ptr<MemoryBudgetState> state) noexcept : state_(std::move(state)) {}

MemoryBudget MemoryBudget::sharing(MemoryBudget& budget) noexcept {
    return MemoryBudget{budget.state_};
}

MemoryReservation MemoryBudget::reserve(std::size_t bytes) {
    return reserve(state_, bytes);
}

MemoryReservation MemoryBudget::reserve(
    const std::shared_ptr<MemoryBudgetState>& state,
    std::size_t bytes
) {
    if (bytes > state->limit - state->used) {
        throw std::bad_alloc{};
    }

    state->used += bytes;
    state->peak = std::max(state->peak, state->used);

    return MemoryReservation{state, bytes};
}

void* MemoryBudget::allocate(
    const std::shared_ptr<MemoryBudgetState>& state,
    std::size_t bytes,
    std::size_t alignment
) {
    alignment = std::max(alignment, alignof(AllocationHeader));
    const auto header_size = allocation_header_size(alignment);

    if (bytes > std::numeric_limits<std::size_t>::max() - header_size) {
        throw std::bad_alloc{};
    }

    const auto total_bytes = header_size + bytes;
    auto reservation = reserve(state, total_bytes);

    // If allocation throws, the local reservation releases automatically.
    auto* storage = static_cast<std::byte*>(
        ::operator new(total_bytes, std::align_val_t{alignment})
    );

    ::new (static_cast<void*>(storage)) AllocationHeader{std::move(reservation)};

    return storage + header_size;
}

void MemoryBudget::deallocate(void* pointer, std::size_t alignment) noexcept {
    alignment = std::max(alignment, alignof(AllocationHeader));
    const auto header_size = allocation_header_size(alignment);

    auto* storage = static_cast<std::byte*>(pointer) - header_size;
    auto* header = static_cast<AllocationHeader*>(static_cast<void*>(storage));

    // Keep the charge until the underlying allocation has been freed.
    MemoryReservation reservation{std::move(header->reservation)};
    header->~AllocationHeader();

    ::operator delete(storage, std::align_val_t{alignment});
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
