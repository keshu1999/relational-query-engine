#include "rqe/sort/sort_metrics.hpp"
#include "common/test_helpers.hpp"

#include <cmath>
#include <cstdint>

namespace {
using rqe::log2_factorial;
using rqe::test::require;

void test_trivial_inputs() {
    require(log2_factorial(0) == 0.0, "log2(0!) must be 0");
    require(log2_factorial(1) == 0.0, "log2(1!) must be 0");
}

void test_known_values() {
    require(std::abs(log2_factorial(2) - 1.0) < 1e-9, "log2(2!) must be 1");
    // log2(24) for 4! and log2(3628800) for 10!.
    require(std::abs(log2_factorial(4) - std::log2(24.0)) < 1e-9, "log2(4!) is incorrect");
    require(std::abs(log2_factorial(10) - std::log2(3628800.0)) < 1e-9, "log2(10!) is incorrect");
}

void test_monotonic_and_finite() {
    double previous = 0.0;
    for (std::uint64_t n = 2; n <= 1000; n++) {
        const double value = log2_factorial(n);
        require(value > previous, "log2(n!) must grow strictly");
        previous = value;
    }
    const double large = log2_factorial(100000000);
    require(std::isfinite(large) && large > 0.0, "large n must stay finite");
}

void test_lists_cap_while_totals_stay_exact() {
    rqe::SortMetrics metrics;
    const std::uint64_t runs = rqe::SortMetrics::listed_entries_limit + 500;
    for (std::uint64_t i = 1; i <= runs; i++) {
        metrics.record_initial_run({i, 10 * i});
        metrics.record_intermediate_merge({2, {i, i}});
    }
    require(metrics.initial_runs.size() == rqe::SortMetrics::listed_entries_limit &&
            metrics.intermediate_merges.size() == rqe::SortMetrics::listed_entries_limit,
            "metric lists must stop at their limit");
    require(metrics.initial_run_count == runs && metrics.intermediate_merge_count == runs,
            "counts must include entries beyond the listed ones");
    require(metrics.initial_run_rows == runs * (runs + 1) / 2 && metrics.initial_run_bytes == 5 * runs * (runs + 1),
            "run size totals must be exact");
    require(metrics.initial_runs.front().rows == 1 && metrics.initial_runs.back().rows == rqe::SortMetrics::listed_entries_limit,
            "the list must keep the first entries");
}
}

int main() {
    return rqe::test::run_tests({
        {"trivial inputs", test_trivial_inputs},
        {"known values", test_known_values},
        {"monotonic and finite", test_monotonic_and_finite},
        {"lists cap while totals stay exact", test_lists_cap_while_totals_stay_exact},
    });
}
