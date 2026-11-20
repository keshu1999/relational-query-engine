#ifndef RQE_EXECUTION_MEMORY_BUDGET_HPP
#define RQE_EXECUTION_MEMORY_BUDGET_HPP

#include <cstddef>
#include <memory>

namespace rqe {

template <typename T>
class BudgetAllocator;

struct MemoryBudgetState;

// Keeps its accounting state alive, even after the originating budget is destroyed.
class MemoryReservation {
public:
    MemoryReservation() noexcept = default;
    ~MemoryReservation();

    MemoryReservation(const MemoryReservation&) = delete;
    MemoryReservation& operator=(const MemoryReservation&) = delete;

    MemoryReservation(MemoryReservation&& other) noexcept;
    MemoryReservation& operator=(MemoryReservation&& other) noexcept;

    [[nodiscard]] std::size_t bytes() const noexcept;

    // Release only after the covered storage has been freed.
    void reset() noexcept;

private:
    friend class MemoryBudget;

    MemoryReservation(
        std::shared_ptr<MemoryBudgetState> state,
        std::size_t bytes
    ) noexcept;

    std::shared_ptr<MemoryBudgetState> state_;
    std::size_t bytes_ = 0;
};

// Covers the budget's per-allocation header with margin, for estimates made before allocating.
inline constexpr std::size_t allocation_slack_bytes = 64;

// Single-threaded accounting, where reserve() alone does not allocate storage.
class MemoryBudget {
public:
    explicit MemoryBudget(std::size_t limit_bytes);

    // A second view of the same accounting, so reservations through either count against one limit.
    [[nodiscard]] static MemoryBudget sharing(MemoryBudget& budget) noexcept;

    MemoryBudget(const MemoryBudget&) = delete;
    MemoryBudget& operator=(const MemoryBudget&) = delete;
    MemoryBudget(MemoryBudget&&) = delete;
    MemoryBudget& operator=(MemoryBudget&&) = delete;

    // Throws std::bad_alloc if the request exceeds the remaining budget.
    // A rejected request leaves existing reservations and counters unchanged.
    [[nodiscard]] MemoryReservation reserve(std::size_t bytes);

    [[nodiscard]] std::size_t limit_bytes() const noexcept;
    [[nodiscard]] std::size_t used_bytes() const noexcept;
    [[nodiscard]] std::size_t remaining_bytes() const noexcept;
    [[nodiscard]] std::size_t peak_bytes() const noexcept;

private:
    template <typename T>
    friend class BudgetAllocator;

    explicit MemoryBudget(std::shared_ptr<MemoryBudgetState> state) noexcept;

    static MemoryReservation reserve(
        const std::shared_ptr<MemoryBudgetState>& state,
        std::size_t bytes
    );

    static void* allocate(
        const std::shared_ptr<MemoryBudgetState>& state,
        std::size_t bytes,
        std::size_t alignment
    );

    static void deallocate(void* pointer, std::size_t alignment) noexcept;

    std::shared_ptr<MemoryBudgetState> state_;
};

}

#endif
