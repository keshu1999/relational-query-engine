#include "rqe/execution/memory_budget.hpp"

#include "common/test_helpers.hpp"

#include <cstddef>
#include <limits>
#include <new>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace {

using rqe::MemoryBudget;
using rqe::MemoryReservation;
using rqe::test::require;
using rqe::test::require_throws;

void check_budget(const MemoryBudget& budget, std::size_t limit,
                  std::size_t used, std::size_t peak) {
    require(budget.limit_bytes() == limit, "budget limit changed");
    require(budget.used_bytes() == used, "incorrect reserved byte count");
    require(budget.remaining_bytes() == limit - used, "incorrect available byte count");
    require(budget.peak_bytes() == peak, "incorrect peak reservation count");
}

void test_initial_state_and_minimum_limit() {
    MemoryBudget budget{1};
    check_budget(budget, 1, 0, 0);
    auto reservation = budget.reserve(1);
    require(reservation.bytes() == 1, "minimum reservation has wrong size");
    check_budget(budget, 1, 1, 1);
    require_throws<std::bad_alloc>([&] { (void)budget.reserve(1); },
                                  "exhausted minimum budget accepted another byte");
}

void test_zero_limit_rejected() {
    require_throws<std::invalid_argument>([] { MemoryBudget budget{0}; },
                                         "zero budget must be rejected");
}

void test_default_reservation() {
    MemoryReservation reservation;
    require(reservation.bytes() == 0, "default reservation is not empty");
    reservation.reset();
    reservation.reset();
    require(reservation.bytes() == 0, "reset changed an empty reservation");
}

void test_zero_byte_reservation() {
    MemoryBudget budget{1000};
    auto empty = budget.reserve(0);
    check_budget(budget, 1000, 0, 0);
    auto full = budget.reserve(1000);
    auto another_empty = budget.reserve(0);
    require(empty.bytes() == 0 && another_empty.bytes() == 0,
            "zero-byte reservations must remain empty even at capacity");
    another_empty.reset();
    check_budget(budget, 1000, 1000, 1000);
}

void test_shared_reservations_and_scope_cleanup() {
    MemoryBudget budget{1000};
    {
        auto first = budget.reserve(600);
        {
            auto second = budget.reserve(400);
            check_budget(budget, 1000, 1000, 1000);
            require_throws<std::bad_alloc>([&] { (void)budget.reserve(1); },
                                          "combined reservations exceeded the budget");
        }
        check_budget(budget, 1000, 600, 1000);
    }
    check_budget(budget, 1000, 0, 1000);
}

void test_failed_reservation_preserves_state() {
    MemoryBudget budget{1000};
    auto first = budget.reserve(600);
    require_throws<std::bad_alloc>([&] { (void)budget.reserve(500); },
                                  "over-budget reservation must fail");
    check_budget(budget, 1000, 600, 600);
    require(first.bytes() == 600, "failure changed an existing reservation");
    auto remaining = budget.reserve(400);
    check_budget(budget, 1000, 1000, 1000);
}

void test_reset_is_idempotent_and_capacity_reusable() {
    MemoryBudget budget{1000};
    auto reservation = budget.reserve(600);
    reservation.reset();
    reservation.reset();
    require(reservation.bytes() == 0, "reset retained the reservation size");
    check_budget(budget, 1000, 0, 600);
    reservation = budget.reserve(400);
    check_budget(budget, 1000, 400, 600);
    reservation.reset();
    auto full = budget.reserve(1000);
    check_budget(budget, 1000, 1000, 1000);
}

void test_exception_unwinding_releases_reservation() {
    MemoryBudget budget{1000};
    auto existing = budget.reserve(200);
    require_throws<std::runtime_error>([&] {
        auto temporary = budget.reserve(600);
        throw std::runtime_error("simulated failure after reservation");
    }, "downstream error was lost");
    check_budget(budget, 1000, 200, 800);
    auto remaining = budget.reserve(800);
    check_budget(budget, 1000, 1000, 1000);
}

void test_move_construction_transfers_ownership() {
    MemoryBudget budget{1000};
    {
        auto source = budget.reserve(600);
        MemoryReservation destination{std::move(source)};
        require(source.bytes() == 0 && destination.bytes() == 600,
                "move construction did not transfer ownership");
        source.reset();
        check_budget(budget, 1000, 600, 600);
        source = budget.reserve(100);
        check_budget(budget, 1000, 700, 700);
    }
    check_budget(budget, 1000, 0, 700);
}

void test_move_assignment_within_budget() {
    MemoryBudget budget{1000};
    auto source = budget.reserve(600);
    auto destination = budget.reserve(200);
    destination = std::move(source);
    require(source.bytes() == 0 && destination.bytes() == 600,
            "move assignment did not transfer ownership");
    check_budget(budget, 1000, 600, 800);
    source.reset();
    destination.reset();
    check_budget(budget, 1000, 0, 800);
}

void test_move_assignment_between_budgets() {
    MemoryBudget first{1000};
    MemoryBudget second{500};
    auto source = first.reserve(600);
    auto destination = second.reserve(200);
    destination = std::move(source);
    check_budget(first, 1000, 600, 600);
    check_budget(second, 500, 0, 200);
    require(source.bytes() == 0 && destination.bytes() == 600,
            "cross-budget move retained the wrong reservation");
    destination.reset();
    check_budget(first, 1000, 0, 600);
}

void test_empty_moves() {
    MemoryReservation empty;
    MemoryReservation moved{std::move(empty)};
    require(empty.bytes() == 0 && moved.bytes() == 0, "moving empty state changed its size");
    MemoryBudget budget{1000};
    auto occupied = budget.reserve(600);
    occupied = std::move(moved);
    require(occupied.bytes() == 0, "assigning empty state retained a reservation");
    check_budget(budget, 1000, 0, 600);
}

void test_self_move_preserves_reservation() {
    MemoryBudget budget{1000};
    auto reservation = budget.reserve(600);
    auto& alias = reservation;
    reservation = std::move(alias);
    require(reservation.bytes() == 600, "self-move lost the reservation");
    check_budget(budget, 1000, 600, 600);
    reservation.reset();
    check_budget(budget, 1000, 0, 600);
}

void test_reservation_outlives_budget() {
    auto reservation = [] {
        MemoryBudget budget{1000};
        return budget.reserve(600);
    }();
    require(reservation.bytes() == 600, "destroying budget invalidated its reservation");
    MemoryReservation moved{std::move(reservation)};
    require(moved.bytes() == 600 && reservation.bytes() == 0,
            "reservation cannot be transferred after budget destruction");
    // Destruction must safely release the remaining shared accounting state.
}

void test_overflow_boundary() {
    const auto maximum = std::numeric_limits<std::size_t>::max();
    MemoryBudget budget{maximum};
    auto almost_full = budget.reserve(maximum - 1);
    require_throws<std::bad_alloc>([&] { (void)budget.reserve(2); },
                                  "overflowing sum bypassed the memory limit");
    check_budget(budget, maximum, maximum - 1, maximum - 1);
    auto last_byte = budget.reserve(1);
    check_budget(budget, maximum, maximum, maximum);
    last_byte.reset();
    almost_full.reset();
    check_budget(budget, maximum, 0, maximum);
}

void test_ownership_contract() {
    static_assert(!std::is_copy_constructible_v<MemoryBudget>);
    static_assert(!std::is_copy_assignable_v<MemoryBudget>);
    static_assert(!std::is_move_constructible_v<MemoryBudget>);
    static_assert(!std::is_move_assignable_v<MemoryBudget>);
    static_assert(!std::is_copy_constructible_v<MemoryReservation>);
    static_assert(!std::is_copy_assignable_v<MemoryReservation>);
    static_assert(std::is_nothrow_move_constructible_v<MemoryReservation>);
    static_assert(std::is_nothrow_move_assignable_v<MemoryReservation>);
    static_assert(std::is_nothrow_destructible_v<MemoryReservation>);
    static_assert(noexcept(std::declval<MemoryReservation&>().reset()));
}

}

int main() {
    return rqe::test::run_tests({
        {"initial state and minimum limit", test_initial_state_and_minimum_limit},
        {"zero limit rejected", test_zero_limit_rejected},
        {"default reservation", test_default_reservation},
        {"zero-byte reservation", test_zero_byte_reservation},
        {"shared reservations and scope cleanup", test_shared_reservations_and_scope_cleanup},
        {"failed reservation preserves state", test_failed_reservation_preserves_state},
        {"reset and capacity reuse", test_reset_is_idempotent_and_capacity_reusable},
        {"exception cleanup", test_exception_unwinding_releases_reservation},
        {"move construction", test_move_construction_transfers_ownership},
        {"move assignment within budget", test_move_assignment_within_budget},
        {"move assignment between budgets", test_move_assignment_between_budgets},
        {"empty moves", test_empty_moves},
        {"self-move", test_self_move_preserves_reservation},
        {"reservation outlives budget", test_reservation_outlives_budget},
        {"overflow boundary", test_overflow_boundary},
        {"ownership contract", test_ownership_contract},
    });
}
