#include "rqe/config/execution_defaults.hpp"
#include "rqe/project/execution_options.hpp"

#include "common/test_helpers.hpp"

namespace {

using rqe::test::require;

// This test builds the options source against a MemHierarchy.h whose page sizes are the placeholder NONE.
void test_placeholder_page_keeps_default() {
    require(rqe::project::ssd_page_bytes() == rqe::config::default_page_bytes,
            "a placeholder page size did not fall back to the default page");
    const auto tiers = rqe::project::make_storage_tiers("ssd", "hdd");
    require(tiers.ssd.page_bytes == rqe::config::default_page_bytes && tiers.hdd.page_bytes == rqe::config::default_page_bytes,
            "placeholder tier pages did not fall back to a usable buffer size");
    const auto options = rqe::project::make_execution_options();
    require(options.page_bytes == rqe::config::default_page_bytes && options.cache_bytes == CACHE_SIZE,
            "options from a header with placeholder pages lost their sizes");
}

}

int main() {
    return rqe::test::run_tests({
        {"placeholder page keeps the default", test_placeholder_page_keeps_default},
    });
}
