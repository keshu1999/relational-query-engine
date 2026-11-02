#ifndef RQE_SORT_RUN_HPP
#define RQE_SORT_RUN_HPP

#include "rqe/storage/run_file.hpp"
#include "rqe/storage/temp_run_file.hpp"

#include <utility>

namespace rqe {

struct RunDescriptor {
    TempRunFile file;
    RunFileInfo info;

    RunDescriptor(TempRunFile&& f, const RunFileInfo& i)
        : file(std::move(f)), info(i) {}
};

}

#endif
