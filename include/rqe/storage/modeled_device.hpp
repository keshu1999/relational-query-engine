#ifndef RQE_STORAGE_MODELED_DEVICE_HPP
#define RQE_STORAGE_MODELED_DEVICE_HPP

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>

namespace rqe {

// A storage device that serves one transfer at a time, each taking its latency plus its size over its bandwidth.
// Run files still go to the real file system, and the device only makes each transfer last as long as it would take there.
// Threads share it, so it locks the one time it keeps.
class ModeledDevice {
public:
    // Throws invalid_argument unless the latency is from 0 to an hour and the bandwidth is finite and at least one byte per second.
    // These bounds keep every transfer's time in range.
    ModeledDevice(double latency_seconds, double bandwidth_bytes_per_second);

    ModeledDevice(const ModeledDevice&) = delete;
    ModeledDevice& operator=(const ModeledDevice&) = delete;

    // Returns once a transfer of bytes that began at start would have finished, after the transfers already queued.
    void finish(std::chrono::steady_clock::time_point start, std::size_t bytes);

    // Nonempty transfers submitted to this device queue, including any still in service.
    [[nodiscard]] std::uint64_t transfers() const;

private:
    std::chrono::duration<double> latency_;
    double bandwidth_;
    mutable std::mutex mutex_;
    std::uint64_t transfers_ = 0;
    std::chrono::steady_clock::time_point free_at_{};
};

}

#endif
