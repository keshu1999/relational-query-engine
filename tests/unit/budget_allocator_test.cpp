#include "rqe/execution/budget_allocator.hpp"
#include "rqe/execution/execution_context.hpp"

#include "common/test_helpers.hpp"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <list>
#include <memory>
#include <new>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace {

using rqe::BudgetAllocator;
using rqe::MemoryBudget;
using rqe::test::require;
using rqe::test::require_throws;
using IntAllocator = BudgetAllocator<int>;
using IntVector = std::vector<int, IntAllocator>;

std::size_t int_allocation_charge(std::size_t count) {
    MemoryBudget budget{4096};
    IntAllocator allocator{budget};
    auto* storage = allocator.allocate(count);
    const auto charge = budget.used_bytes();
    allocator.deallocate(storage, count);
    require(budget.used_bytes() == 0, "deallocate did not release the charge");
    require(charge > count * sizeof(int), "allocation metadata was not charged");
    return charge;
}

void test_default_allocator() {
    IntAllocator first;
    IntAllocator second;
    require(first == second, "default allocators must be interchangeable");
    IntVector values{first};
    values.assign(100, 7);
    values.reserve(200);
    require(values.size() == 100 && values.front() == 7 && values.back() == 7,
            "unbudgeted fallback corrupted values");
}

void test_exact_limit_and_metadata() {
    const auto charge = int_allocation_charge(4);
    MemoryBudget exact{charge};
    IntAllocator allocator{exact};
    auto* storage = allocator.allocate(4);
    require(exact.used_bytes() == charge && exact.remaining_bytes() == 0,
            "exact-fit allocation was not charged correctly");
    for (int i = 0; i < 4; ++i) {
        std::construct_at(storage + i, i + 10);
    }
    require(storage[0] == 10 && storage[3] == 13, "allocated storage is not writable");
    for (int i = 0; i < 4; ++i) {
        std::destroy_at(storage + i);
    }
    allocator.deallocate(storage, 4);
    require(exact.used_bytes() == 0 && exact.peak_bytes() == charge,
            "deallocation lost current or peak accounting");

    MemoryBudget too_small{charge - 1};
    IntAllocator rejected{too_small};
    require_throws<std::bad_alloc>([&] { (void)rejected.allocate(4); },
                                  "allocation ignored metadata when checking the limit");
    require(too_small.used_bytes() == 0 && too_small.peak_bytes() == 0,
            "rejected allocation changed counters");
}

void test_zero_count_allocation() {
    MemoryBudget budget{4096};
    IntAllocator allocator{budget};
    auto* storage = allocator.allocate(0);
    require(budget.used_bytes() > 0, "zero-payload block did not charge its header");
    allocator.deallocate(storage, 0);
    require(budget.used_bytes() == 0, "zero-count allocation leaked its charge");
}

void test_element_count_overflow() {
    MemoryBudget budget{4096};
    BudgetAllocator<std::uint64_t> allocator{budget};
    const auto count = std::numeric_limits<std::size_t>::max() / sizeof(std::uint64_t) + 1;
    require_throws<std::bad_array_new_length>([&] { (void)allocator.allocate(count); },
                                            "element-byte multiplication overflow was accepted");
    require(budget.used_bytes() == 0 && budget.peak_bytes() == 0,
            "overflowing request changed budget counters");
}

void test_header_size_overflow() {
    const auto maximum = std::numeric_limits<std::size_t>::max();
    MemoryBudget budget{maximum};
    BudgetAllocator<std::byte> allocator{budget};
    require_throws<std::bad_alloc>([&] { (void)allocator.allocate(maximum); },
                                  "payload plus header overflow was accepted");
    require(budget.used_bytes() == 0 && budget.peak_bytes() == 0,
            "header overflow changed budget counters");
}

void test_overaligned_storage() {
    struct alignas(256) Element {
        int value = 42;
    };
    MemoryBudget budget{4096};
    {
        std::vector<Element, BudgetAllocator<Element>> values{BudgetAllocator<Element>{budget}};
        values.resize(3);
        require(reinterpret_cast<std::uintptr_t>(values.data()) % alignof(Element) == 0,
                "over-aligned allocation returned a misaligned pointer");
        require(budget.used_bytes() >= values.capacity() * sizeof(Element) + alignof(Element),
                "alignment padding was not included in the charge");
        require(values.front().value == 42 && values.back().value == 42,
                "over-aligned elements were not constructed correctly");
    }
    require(budget.used_bytes() == 0, "over-aligned allocation leaked its charge");
}

void test_vector_growth_and_retained_capacity() {
    MemoryBudget budget{65536};
    {
        IntVector values{IntAllocator{budget}};
        values.assign(8, 42);
        const auto old_charge = budget.used_bytes();
        values.reserve(values.capacity() + 1);
        const auto new_charge = budget.used_bytes();
        require(new_charge > old_charge, "growth did not charge the larger allocation");
        require(budget.peak_bytes() >= old_charge + new_charge,
                "growth did not account for simultaneous old and new storage");
        require(values.size() == 8 && values.front() == 42 && values.back() == 42,
                "growth changed existing values");
        values.clear();
        require(budget.used_bytes() == new_charge, "clear released a retained-capacity charge");
    }
    require(budget.used_bytes() == 0, "vector destruction did not release storage");
}

void test_failed_growth_preserves_vector() {
    MemoryBudget budget{65536};
    IntVector values{IntAllocator{budget}};
    values.assign(8, 42);
    const auto charge = budget.used_bytes();
    const auto capacity = values.capacity();
    const auto* data = values.data();
    auto occupied = budget.reserve(budget.remaining_bytes());
    require_throws<std::bad_alloc>([&] { values.reserve(capacity + 1); },
                                  "growth bypassed the shared budget");
    require(values.data() == data && values.capacity() == capacity && values.size() == 8,
            "failed growth changed storage or size");
    for (int value : values) {
        require(value == 42, "failed growth corrupted elements");
    }
    occupied.reset();
    require(budget.used_bytes() == charge, "failed growth leaked a reservation");
    values.reserve(capacity + 1);
    require(values.capacity() > capacity, "released capacity could not be reused");
}

void test_allocator_copy_move_and_rebinding() {
    MemoryBudget budget{4096};
    MemoryBudget other{4096};
    IntAllocator original{budget};
    const IntAllocator snapshot = original;
    IntAllocator moved{std::move(original)};
    require(original == snapshot && moved == snapshot,
            "allocator move construction changed the source's budget identity");
    IntAllocator assigned{other};
    assigned = std::move(moved);
    require(assigned == snapshot && moved == snapshot,
            "allocator rvalue assignment lost its budget identity");
    BudgetAllocator<double> rebound{assigned};
    require(rebound == original && original == rebound && original != IntAllocator{other},
            "allocator equality or rebinding selected the wrong budget");
    auto* storage = original.allocate(4);
    require(budget.used_bytes() > 0, "moved-from allocator silently became unbudgeted");
    assigned.deallocate(storage, 4);
    require(budget.used_bytes() == 0, "equal allocator could not release another's storage");
}

void test_vector_copy_construction() {
    MemoryBudget budget{65536};
    IntVector source{IntAllocator{budget}};
    source.assign(8, 42);
    const auto original_charge = budget.used_bytes();
    {
        IntVector copy{source};
        require(copy.get_allocator() == source.get_allocator(), "copy escaped its source budget");
        require(budget.used_bytes() > original_charge, "copied storage was not charged");
        copy[0] = 7;
        require(source[0] == 42 && copy[0] == 7, "copy shares mutable element storage");
    }
    require(budget.used_bytes() == original_charge, "copy destruction changed the source charge");
}

void test_vector_move_and_source_reuse() {
    MemoryBudget budget{65536};
    IntVector source{IntAllocator{budget}};
    source.assign(8, 42);
    const auto original_charge = budget.used_bytes();
    IntVector destination{std::move(source)};
    require(destination.size() == 8 && destination[0] == 42,
            "move construction lost elements");
    require(budget.used_bytes() == original_charge, "moving a vector duplicated its charge");
    require(source.get_allocator() == destination.get_allocator(),
            "moved-from vector lost its budget");
    source.clear();
    source.reserve(source.capacity() + 1);
    require(budget.used_bytes() > original_charge, "reusing moved-from vector escaped accounting");
}

void test_copy_assignment_between_budgets() {
    MemoryBudget first{65536};
    MemoryBudget second{65536};
    {
        IntVector source{IntAllocator{first}};
        IntVector destination{IntAllocator{second}};
        source.assign(8, 42);
        destination.assign(4, 7);
        const auto source_charge = first.used_bytes();
        destination = source;
        require(destination == source && destination.get_allocator() == source.get_allocator(),
                "copy assignment did not propagate values and budget");
        require(second.used_bytes() == 0 && first.used_bytes() > source_charge,
                "copy assignment charged the wrong budget or retained old storage");
    }
    require(first.used_bytes() == 0 && second.used_bytes() == 0,
            "copy assignment leaked a budget charge");
}

void test_move_assignment_between_budgets() {
    MemoryBudget first{65536};
    MemoryBudget second{65536};
    {
        IntVector source{IntAllocator{first}};
        IntVector destination{IntAllocator{second}};
        source.assign(8, 42);
        destination.assign(4, 7);
        const auto source_charge = first.used_bytes();
        destination = std::move(source);
        require(destination.size() == 8 && destination[0] == 42,
                "move assignment lost values");
        require(destination.get_allocator() == IntAllocator{first},
                "move assignment did not propagate the allocator");
        require(second.used_bytes() == 0 && first.used_bytes() == source_charge,
                "move assignment retained old storage or duplicated a charge");
    }
    require(first.used_bytes() == 0 && second.used_bytes() == 0,
            "move assignment leaked a budget charge");
}

void test_swap_between_budgets_and_default() {
    MemoryBudget first{65536};
    MemoryBudget second{65536};
    {
        IntVector left{IntAllocator{first}};
        IntVector right{IntAllocator{second}};
        left.assign(8, 42);
        right.assign(4, 7);
        const auto first_charge = first.used_bytes();
        const auto second_charge = second.used_bytes();
        left.swap(right);
        require(left.size() == 4 && left[0] == 7 && right.size() == 8 && right[0] == 42,
                "swap lost values");
        require(left.get_allocator() == IntAllocator{second} && right.get_allocator() == IntAllocator{first},
                "swap did not transfer allocators with storage");
        require(first.used_bytes() == first_charge && second.used_bytes() == second_charge,
                "swap changed allocation charges");
        IntVector unbudgeted{1, 2, 3};
        unbudgeted.swap(left);
        require(left.get_allocator() == IntAllocator{} && unbudgeted.get_allocator() == IntAllocator{second},
                "swap with default allocator lost allocation ownership");
    }
    require(first.used_bytes() == 0 && second.used_bytes() == 0, "swapped containers leaked charges");
}

void test_string_and_node_allocations() {
    MemoryBudget budget{65536};
    {
        using String = std::basic_string<char, std::char_traits<char>, BudgetAllocator<char>>;
        String text(1024, 'x', BudgetAllocator<char>{budget});
        require(text.size() == 1024 && text.front() == 'x' && text.back() == 'x',
                "budgeted string contents are incorrect");
        const auto string_charge = budget.used_bytes();
        require(string_charge > text.capacity() + 1, "string capacity or metadata was not charged");
        {
            std::list<int, IntAllocator> nodes{IntAllocator{budget}};
            nodes.push_back(42);
            nodes.push_back(7);
            require(nodes.front() == 42 && nodes.back() == 7 && budget.used_bytes() > string_charge,
                    "node allocator rebinding lost data or accounting");
        }
        require(budget.used_bytes() == string_charge, "node destruction changed string accounting");
    }
    require(budget.used_bytes() == 0, "string destruction leaked storage");
}

void test_container_outlives_context() {
    auto values = [] {
        rqe::ExecutionContext context{rqe::ExecutionOptions{65536, ".", 42, false}};
        IntVector result{IntAllocator{context.memory()}};
        result.assign(8, 42);
        return result;
    }();
    values.reserve(values.capacity() + 1);
    values.push_back(7);
    require(values.size() == 9 && values.front() == 42 && values.back() == 7,
            "context destruction invalidated container storage or its allocator");
}

struct CopyProbe {
    int copies_before_failure = -1;
    int live = 0;
};

struct ThrowingElement {
    CopyProbe* probe;
    int value;

    ThrowingElement(CopyProbe& state, int number) : probe(&state), value(number) {
        ++probe->live;
    }

    ThrowingElement(const ThrowingElement& other) : probe(other.probe), value(other.value) {
        if (probe->copies_before_failure == 0) {
            throw std::runtime_error("injected element-copy failure");
        }
        if (probe->copies_before_failure > 0) {
            --probe->copies_before_failure;
        }
        ++probe->live;
    }

    ~ThrowingElement() {
        --probe->live;
    }
};

void test_failed_element_copy_releases_new_storage() {
    MemoryBudget budget{65536};
    CopyProbe probe;
    {
        std::vector<ThrowingElement, BudgetAllocator<ThrowingElement>> values{
            BudgetAllocator<ThrowingElement>{budget}
        };
        values.reserve(4);
        values.emplace_back(probe, 42);
        values.emplace_back(probe, 7);
        const auto charge = budget.used_bytes();
        const auto capacity = values.capacity();
        const auto* data = values.data();
        probe.copies_before_failure = 1;
        require_throws<std::runtime_error>([&] { values.reserve(capacity + 1); },
                                           "element-copy failure was not propagated");
        require(values.data() == data && values.capacity() == capacity && values.size() == 2,
                "failed copy replaced the original vector storage");
        require(values[0].value == 42 && values[1].value == 7 && probe.live == 2,
                "failed copy corrupted originals or leaked constructed elements");
        require(budget.used_bytes() == charge, "failed element copy leaked its new allocation charge");
    }
    require(probe.live == 0 && budget.used_bytes() == 0, "exception cleanup leaked objects or storage");
}

void test_allocator_traits() {
    using Traits = std::allocator_traits<IntAllocator>;
    static_assert(std::is_same_v<Traits::rebind_alloc<double>, BudgetAllocator<double>>);
    static_assert(Traits::propagate_on_container_copy_assignment::value);
    static_assert(Traits::propagate_on_container_move_assignment::value);
    static_assert(Traits::propagate_on_container_swap::value);
    static_assert(!Traits::is_always_equal::value);
    static_assert(std::is_nothrow_copy_constructible_v<IntAllocator>);
    static_assert(std::is_nothrow_move_constructible_v<IntAllocator>);
    static_assert(std::is_nothrow_move_assignable_v<IntAllocator>);
}

}

int main() {
    return rqe::test::run_tests({
        {"default allocator", test_default_allocator},
        {"exact limit and metadata", test_exact_limit_and_metadata},
        {"zero-count allocation", test_zero_count_allocation},
        {"element-count overflow", test_element_count_overflow},
        {"header-size overflow", test_header_size_overflow},
        {"over-aligned storage", test_overaligned_storage},
        {"vector growth and retained capacity", test_vector_growth_and_retained_capacity},
        {"failed growth preserves vector", test_failed_growth_preserves_vector},
        {"allocator copy, move, and rebinding", test_allocator_copy_move_and_rebinding},
        {"vector copy construction", test_vector_copy_construction},
        {"vector move and source reuse", test_vector_move_and_source_reuse},
        {"cross-budget copy assignment", test_copy_assignment_between_budgets},
        {"cross-budget move assignment", test_move_assignment_between_budgets},
        {"swap between budgets and default", test_swap_between_budgets_and_default},
        {"string and node allocations", test_string_and_node_allocations},
        {"container outlives context", test_container_outlives_context},
        {"failed element copy releases new storage", test_failed_element_copy_releases_new_storage},
        {"allocator traits", test_allocator_traits},
    });
}
