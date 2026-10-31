#ifndef RQE_EXECUTION_BUDGET_ALLOCATOR_HPP
#define RQE_EXECUTION_BUDGET_ALLOCATOR_HPP

#include "rqe/execution/memory_budget.hpp"

#include <cstddef>
#include <limits>
#include <memory>
#include <new>
#include <type_traits>

namespace rqe {

template <typename T>
class BudgetAllocator {
public:
    using value_type = T;

    using propagate_on_container_copy_assignment = std::true_type;
    using propagate_on_container_move_assignment = std::true_type;
    using propagate_on_container_swap = std::true_type;
    using is_always_equal = std::false_type;

    BudgetAllocator() noexcept = default;

    BudgetAllocator(const BudgetAllocator&) noexcept = default;
    BudgetAllocator& operator=(const BudgetAllocator&) noexcept = default;

    explicit BudgetAllocator(MemoryBudget& budget) noexcept
        : state_(budget.state_) {
    }

    template <typename U>
    BudgetAllocator(const BudgetAllocator<U>& other) noexcept
        : state_(other.state_) {
    }

    [[nodiscard]] T* allocate(std::size_t count) {
        if (count > std::numeric_limits<std::size_t>::max() / sizeof(T)) {
            throw std::bad_array_new_length{};
        }

        if (!state_) {
            return std::allocator<T>{}.allocate(count);
        }

        return static_cast<T*>(
            MemoryBudget::allocate(state_, count * sizeof(T), alignof(T))
        );
    }

    void deallocate(T* pointer, std::size_t count) noexcept {
        if (!state_) {
            std::allocator<T>{}.deallocate(pointer, count);
            return;
        }

        MemoryBudget::deallocate(pointer, alignof(T));
    }

    template <typename U>
    [[nodiscard]] bool operator==(
        const BudgetAllocator<U>& other
    ) const noexcept {
        return state_ == other.state_;
    }

private:
    template <typename U>
    friend class BudgetAllocator;

    std::shared_ptr<MemoryBudgetState> state_;
};

}

#endif
