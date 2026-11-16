#ifndef RQE_SORT_RUN_HPP
#define RQE_SORT_RUN_HPP

#include "rqe/execution/memory_budget.hpp"
#include "rqe/sort/row_comparator.hpp"
#include "rqe/storage/run_file.hpp"
#include "rqe/storage/temp_run_file.hpp"

#include <cstdint>
#include <utility>

namespace rqe {

/**
How a run relates to the run before it when both were found in key order.
This is so that the final merge can read them back to back.
    After: Every key is at or above the previous run's last key
    Before: Every key is strictly below its first
*/
enum class RunLink : std::uint8_t {
    None,
    After,
    Before
};

struct RunDescriptor {
    TempRunFile file;
    RunFileInfo info;
    // Charges the file's path string, which the budgeted allocators do not cover.
    MemoryReservation path_charge;
    RunLink link = RunLink::None;
    // The key offset where this run meets the run before it in its chain's reading order, found by the comparison that linked them.
    // One byte fits beside the link, so descriptors stay their size and as many fit in their share of the budget.
    std::uint8_t link_offset = unknown_key_offset;

    RunDescriptor(TempRunFile&& f, const RunFileInfo& i, MemoryReservation charge = {})
        : file(std::move(f)), info(i), path_charge(std::move(charge)) {}
};

}

#endif
