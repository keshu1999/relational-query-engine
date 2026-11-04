#include "rqe/execution/execution_context.hpp"
#include "rqe/config/execution_defaults.hpp"

#include "common/test_helpers.hpp"

#include <filesystem>
#include <new>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <utility>

namespace {

using rqe::test::require;
using rqe::test::require_throws;

void test_default_options() {
    const rqe::ExecutionContext context;
    const auto& options = context.options();
    require(options.memory_budget_bytes == rqe::config::default_memory_budget_bytes,
            "default memory budget differs from the engine configuration");
    require(options.temporary_directory == std::filesystem::temp_directory_path(),
            "default temporary directory differs from the system directory");
    require(options.random_seed == 42, "incorrect default random seed");
    require(!options.tracing_enabled, "tracing must default to disabled");
}

void test_explicit_options() {
    const rqe::ExecutionContext context{rqe::ExecutionOptions{
        1024,
        ".",
        123,
        true
    }};
    const auto& options = context.options();
    require(options.memory_budget_bytes == 1024, "custom memory budget was not preserved");
    require(options.temporary_directory == std::filesystem::path{"."},
            "explicit temporary directory was not preserved");
    require(options.random_seed == 123, "custom random seed was not preserved");
    require(options.tracing_enabled, "custom tracing setting was not preserved");
}

void test_owned_options() {
    rqe::ExecutionOptions options{
        2048,
        "original-directory",
        7,
        true
    };
    const rqe::ExecutionContext context{options};
    options.memory_budget_bytes = 4096;
    options.temporary_directory = "replacement-directory";
    options.random_seed = 99;
    options.tracing_enabled = false;

    require(context.options().memory_budget_bytes == 2048, "source mutation changed the budget");
    require(context.options().temporary_directory == std::filesystem::path{"original-directory"},
            "source mutation changed the temporary directory");
    require(context.options().random_seed == 7, "source mutation changed the random seed");
    require(context.options().tracing_enabled, "source mutation changed tracing");
}

void test_zero_budget_rejected() {
    require_throws<std::invalid_argument>([] {
            const rqe::ExecutionContext context{rqe::ExecutionOptions{
                0,
                ".",
                42,
                false
            }};
        },
        "zero memory budget must throw std::invalid_argument"
    );
}

void test_minimum_positive_budget() {
    const rqe::ExecutionContext context{rqe::ExecutionOptions{
        1,
        ".",
        0,
        false
    }};
    require(context.options().memory_budget_bytes == 1, "one-byte budget must be accepted");
    require(context.options().random_seed == 0, "zero is a valid random seed");
}

void test_initial_statistics() {
    const rqe::ExecutionContext context{rqe::ExecutionOptions{
        1024,
        ".",
        42,
        false
    }};
    const auto& stats = context.stats();
    require(stats.rows_scanned == 0, "rows_scanned must start at zero");
    require(stats.row_comparisons == 0, "row_comparisons must start at zero");
    require(stats.key_column_comparisons == 0, "key_column_comparisons must start at zero");
    require(stats.bytes_read == 0, "bytes_read must start at zero");
    require(stats.bytes_written == 0, "bytes_written must start at zero");
}

void test_mutable_and_const_statistics() {
    rqe::ExecutionContext context{rqe::ExecutionOptions{
        1024,
        ".",
        42,
        false
    }};
    auto& stats = context.stats();
    stats.rows_scanned += 3;
    stats.row_comparisons += 4;
    stats.key_column_comparisons += 7;
    stats.bytes_read += 128;
    stats.bytes_written += 256;

    const auto& view = std::as_const(context).stats();
    require(&view == &stats, "const and mutable accessors must reference the same statistics");
    require(view.rows_scanned == 3, "rows_scanned update was lost");
    require(view.row_comparisons == 4, "row_comparisons update was lost");
    require(view.key_column_comparisons == 7, "key_column_comparisons update was lost");
    require(view.bytes_read == 128, "bytes_read update was lost");
    require(view.bytes_written == 256, "bytes_written update was lost");
    context.stats().rows_scanned++;
    require(view.rows_scanned == 4, "statistics access must not reset accumulated counters");
}

void test_independent_context_statistics() {
    const rqe::ExecutionOptions options{
        1024,
        ".",
        42,
        false
    };
    rqe::ExecutionContext first{options};
    rqe::ExecutionContext second{options};
    first.stats() = rqe::ExecutionStats{
        3,
        4,
        7,
        128,
        256,
        {}
    };

    require(&first.stats() != &second.stats(), "contexts must not share statistics storage");
    const auto& stats = second.stats();
    require(stats.rows_scanned == 0 && stats.row_comparisons == 0 &&
            stats.key_column_comparisons == 0 && stats.bytes_read == 0 && stats.bytes_written == 0,
            "updating one context changed another context's counters");
}

void test_context_api_contract() {
    using Context = rqe::ExecutionContext;
    static_assert(!std::is_copy_constructible_v<Context>);
    static_assert(!std::is_copy_assignable_v<Context>);
    static_assert(!std::is_move_constructible_v<Context>);
    static_assert(!std::is_move_assignable_v<Context>);
    static_assert(!std::is_convertible_v<rqe::ExecutionOptions, Context>);
    static_assert(std::is_same_v<decltype(std::declval<Context&>().options()),
                                const rqe::ExecutionOptions&>);
    static_assert(std::is_same_v<decltype(std::declval<const Context&>().options()),
                                const rqe::ExecutionOptions&>);
    static_assert(std::is_same_v<decltype(std::declval<Context&>().stats()), rqe::ExecutionStats&>);
    static_assert(std::is_same_v<decltype(std::declval<const Context&>().stats()),
                                const rqe::ExecutionStats&>);
    static_assert(noexcept(std::declval<const Context&>().options()));
    static_assert(noexcept(std::declval<Context&>().stats()));
    static_assert(noexcept(std::declval<const Context&>().stats()));
    static_assert(std::is_same_v<decltype(std::declval<Context&>().memory()), rqe::MemoryBudget&>);
    static_assert(std::is_same_v<decltype(std::declval<const Context&>().memory()),
                                const rqe::MemoryBudget&>);
    static_assert(noexcept(std::declval<Context&>().memory()));
    static_assert(noexcept(std::declval<const Context&>().memory()));
}

void test_shared_context_memory_budget() {
    rqe::ExecutionContext context{
        rqe::ExecutionOptions{
            1000,
            ".",
            42,
            false
        }
    };
    const auto& view = std::as_const(context).memory();
    require(&view == &context.memory(), "memory accessors must return the same budget");
    require(view.limit_bytes() == 1000 && view.used_bytes() == 0 && view.peak_bytes() == 0,
            "context did not initialize memory from its options");
    auto first = context.memory().reserve(600);
    require_throws<std::bad_alloc>([&] {
            (void)context.memory().reserve(500);
        },
        "context clients bypassed their shared limit"
    );
    auto second = context.memory().reserve(400);
    require(view.used_bytes() == 1000 && view.remaining_bytes() == 0,
            "const view did not observe shared reservations");
    first.reset();
    second.reset();
    require(view.used_bytes() == 0 && view.peak_bytes() == 1000,
            "context lost memory release or peak accounting");
}

void test_independent_context_memory_budgets() {
    const rqe::ExecutionOptions options{1000, ".", 42, false};
    rqe::ExecutionContext first{options};
    rqe::ExecutionContext second{options};
    auto first_reservation = first.memory().reserve(1000);
    require(second.memory().used_bytes() == 0 && second.memory().peak_bytes() == 0,
            "independent contexts share accounting state");
    auto second_reservation = second.memory().reserve(1000);
    first_reservation.reset();
    require(second.memory().used_bytes() == 1000,
            "releasing one context's reservation changed another");
}

void test_reservation_outlives_context() {
    auto reservation = [] {
        rqe::ExecutionContext context{rqe::ExecutionOptions{1000, ".", 42, false}};
        return context.memory().reserve(600);
    }();
    require(reservation.bytes() == 600, "context destruction invalidated its reservation");
    reservation.reset();
    require(reservation.bytes() == 0, "reservation could not release after context destruction");
}

}

int main(int argc, char* argv[]) {
    if (argc == 2 && std::string_view{argv[1]} == "--explicit-options-only") {
        return rqe::test::run_tests({{"explicit options without system temp lookup", test_explicit_options}});
    }
    if (argc != 1) {
        return 1;
    }
    return rqe::test::run_tests({
        {"default options", test_default_options},
        {"explicit options", test_explicit_options},
        {"owned options", test_owned_options},
        {"zero budget rejected", test_zero_budget_rejected},
        {"minimum positive budget", test_minimum_positive_budget},
        {"initial statistics", test_initial_statistics},
        {"mutable and const statistics", test_mutable_and_const_statistics},
        {"independent context statistics", test_independent_context_statistics},
        {"context API contract", test_context_api_contract},
        {"shared context memory budget", test_shared_context_memory_budget},
        {"independent context memory budgets", test_independent_context_memory_budgets},
        {"reservation outlives context", test_reservation_outlives_context},
    });
}
