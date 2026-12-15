#ifndef RQE_STORAGE_FAILURE_HPP
#define RQE_STORAGE_FAILURE_HPP

#include <exception>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>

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

// What a failure adds about a file the system refused to remove, naming the file and the refusal, or nothing when there was none.
// A kind such as "scratch file" says what the file is, and an empty one names the path alone.
[[nodiscard]] inline std::string left_behind(std::string_view kind, const std::filesystem::path& path, const std::error_code& refusal) {
    if (!refusal) {
        return {};
    }
    const std::string named = kind.empty() ? std::string{} : "the " + std::string{kind} + " ";
    return ", and " + named + path.string() + " could not be removed: " + refusal.message();
}

}

#endif
