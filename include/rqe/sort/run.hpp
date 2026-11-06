#ifndef RQE_SORT_RUN_HPP
#define RQE_SORT_RUN_HPP

#include "rqe/execution/memory_budget.hpp"
#include "rqe/storage/run_file.hpp"
#include "rqe/storage/temp_run_file.hpp"

#include <utility>

namespace rqe {

struct RunDescriptor {
    TempRunFile file;
    RunFileInfo info;
    // Charges the file's path string, which the budgeted allocators do not cover.
    MemoryReservation path_charge;

    RunDescriptor(TempRunFile&& f, const RunFileInfo& i, MemoryReservation charge = {})
        : file(std::move(f)), info(i), path_charge(std::move(charge)) {}
};

}

#endif
