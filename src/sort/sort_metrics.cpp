#include "rqe/sort/sort_metrics.hpp"

#include <cmath>

namespace rqe {

double log2_factorial(std::uint64_t n) {
    if (n <= 1) {
        return 0.0;
    }
    return std::lgamma(static_cast<double>(n) + 1.0) / std::log(2.0);
}

}
