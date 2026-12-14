#ifndef RQE_STORAGE_FAILURE_HPP
#define RQE_STORAGE_FAILURE_HPP

#include <exception>
#include <stdexcept>
#include <string>

namespace rqe {

// Rethrows the failure being handled with what its cleanup could not undo, so the user learns what to check or remove.
// It must be called inside a catch block, and the original error's message comes first.
[[noreturn]] inline void rethrow_adding(const std::string& detail) {
    std::string reason = "the change failed";
    try {
        throw;
    } catch (const std::exception& failure) {
        reason = failure.what();
    } catch (...) {
    }
    throw std::runtime_error(reason + detail);
}

}

#endif
