#include "rqe/project/execution_options.hpp"

#include "common/test_helpers.hpp"

#include <cstddef>
#include <limits>
#include <stdexcept>

namespace {

using rqe::project::make_execution_options;
using rqe::test::require;
using rqe::test::require_throws;

void test_default_budget() {
    const rqe::ExecutionContext context{make_execution_options()};
    require(context.options().memory_budget_bytes == MEMORY_SIZE,
            "project default must use MEMORY_SIZE");
}

void test_hierarchy_sizes() {
    const auto profiles = rqe::project::make_storage_tiers("ssd", "hdd", true);
    require(profiles.ssd.page_bytes == SSD_PAGE_SIZE && profiles.hdd.page_bytes == HDD_PAGE_SIZE &&
            profiles.ssd.capacity_bytes == SSD_SIZE && profiles.hdd.capacity_bytes == HDD_SIZE &&
            profiles.ssd.latency_seconds == SSD_LATENCY && profiles.hdd.latency_seconds == HDD_LATENCY &&
            profiles.ssd.bandwidth_bytes_per_second == SSD_BANDWIDTH && profiles.hdd.bandwidth_bytes_per_second == HDD_BANDWIDTH,
            "tier profiles differ from MemHierarchy.h");
    const auto options = make_execution_options();
    require(options.cache_bytes == CACHE_SIZE && options.page_bytes == SSD_PAGE_SIZE,
            "project options must take the cache and page sizes from MemHierarchy.h");
}

void test_smaller_budgets() {
    const std::size_t budgets[]{1, 1024, MEMORY_SIZE - 1};
    for (const auto budget : budgets) {
        const rqe::ExecutionContext context{make_execution_options(budget)};
        require(context.options().memory_budget_bytes == budget,
                "smaller project budget was changed");
    }
}

void test_exact_limit() {
    const auto options = make_execution_options(MEMORY_SIZE);
    require(options.memory_budget_bytes == MEMORY_SIZE,
            "exact project limit must be accepted");
}

void test_zero_budget_rejected() {
    require_throws<std::invalid_argument>([] {
        (void)make_execution_options(0);
    }, "zero project budget must be rejected");
}

void test_over_limit_rejected() {
    require_throws<std::invalid_argument>([] {
        (void)make_execution_options(MEMORY_SIZE + 1);
    }, "budget one byte above the project cap must be rejected");
}

void test_maximum_budget_rejected() {
    require_throws<std::invalid_argument>([] {
        (void)make_execution_options(std::numeric_limits<std::size_t>::max());
    }, "maximum size_t budget must be rejected without overflow");
}

void test_other_defaults_preserved() {
    const rqe::ExecutionOptions defaults;
    const auto options = make_execution_options(1024);
    require(options.temporary_directory == defaults.temporary_directory,
            "project options changed the temporary-directory default");
    require(options.random_seed == defaults.random_seed,
            "project options changed the random-seed default");
    require(options.tracing_enabled == defaults.tracing_enabled,
            "project options changed the tracing default");
}

void test_generic_context_remains_configurable() {
    const rqe::ExecutionContext context{rqe::ExecutionOptions{
        MEMORY_SIZE + 1, ".", 7, false
    }};
    require(context.options().memory_budget_bytes == MEMORY_SIZE + 1,
            "project cap must not constrain generic execution contexts");
}

}

int main() {
    return rqe::test::run_tests({
        {"default project budget", test_default_budget},
        {"hierarchy sizes", test_hierarchy_sizes},
        {"smaller project budgets", test_smaller_budgets},
        {"exact project limit", test_exact_limit},
        {"zero project budget rejected", test_zero_budget_rejected},
        {"over-limit project budget rejected", test_over_limit_rejected},
        {"maximum project budget rejected", test_maximum_budget_rejected},
        {"other defaults preserved", test_other_defaults_preserved},
        {"generic context remains configurable", test_generic_context_remains_configurable},
    });
}
