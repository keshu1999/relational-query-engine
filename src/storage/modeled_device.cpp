#include "rqe/storage/modeled_device.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <thread>

namespace rqe {

ModeledDevice::ModeledDevice(double latency_seconds, double bandwidth_bytes_per_second)
    : latency_(latency_seconds), bandwidth_(bandwidth_bytes_per_second) {
    constexpr double longest_latency_seconds = 3600;
    if (!std::isfinite(latency_seconds) || latency_seconds < 0 || latency_seconds > longest_latency_seconds ||
        !std::isfinite(bandwidth_bytes_per_second) || bandwidth_bytes_per_second < 1) {
        throw std::invalid_argument("A modeled device needs a latency of 0 to 3600 seconds and a finite bandwidth of at least 1 byte per second");
    }
}

void ModeledDevice::finish(std::chrono::steady_clock::time_point start, std::size_t bytes) {
    const auto duration = std::chrono::duration_cast<std::chrono::steady_clock::duration>(
        latency_ + std::chrono::duration<double>(static_cast<double>(bytes) / bandwidth_));
    std::chrono::steady_clock::time_point done;
    {
        const std::lock_guard lock(mutex_);
        done = std::max(start, free_at_) + duration;
        free_at_ = done;
        transfers_ += bytes != 0;
    }
    std::this_thread::sleep_until(done);
}

std::uint64_t ModeledDevice::transfers() const {
    const std::lock_guard lock(mutex_);
    return transfers_;
}

}
