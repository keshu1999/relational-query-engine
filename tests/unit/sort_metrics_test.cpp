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
}

int main() {
    return rqe::test::run_tests({
        {"trivial inputs", test_trivial_inputs},
        {"known values", test_known_values},
        {"monotonic and finite", test_monotonic_and_finite},
    });
}
