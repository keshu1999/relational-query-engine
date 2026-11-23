#ifndef RQE_STORAGE_RUN_IO_HPP
#define RQE_STORAGE_RUN_IO_HPP

#include "rqe/config/execution_defaults.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>

namespace rqe {

class ExecutionContext;
class ModeledDevice;

struct TierOptions {
    std::filesystem::path directory;
    std::uint64_t capacity_bytes = 0;
    std::size_t page_bytes = config::default_page_bytes;
    double latency_seconds = 0;
    double bandwidth_bytes_per_second = 0;
};

struct StorageTierOptions {
    TierOptions ssd;
    TierOptions hdd;
};

struct TierTransfers {
    std::uint64_t bytes_read = 0;
    std::uint64_t bytes_written = 0;
    std::uint64_t read_blocks = 0;
    std::uint64_t written_blocks = 0;
};

// One binding per device, shared by its open files.
struct RunIO {
    ExecutionContext& context;
    ModeledDevice* device;
    TierTransfers* transfers;
};

}

#endif
