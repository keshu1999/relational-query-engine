#include "rqe/storage/temp_run_file.hpp"
#include "rqe/execution/memory_budget.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdint>
#include <random>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>

#if defined(_WIN32)
#include <stdio.h>
#else
#include <sys/resource.h>
#endif

namespace rqe {

namespace {

std::string unique_name(std::random_device& entropy) {
    constexpr char digits[] = "0123456789abcdef";
    std::uniform_int_distribution<std::uint32_t> distribution;
    std::string name = "rqe-";
    for (int block = 0; block < 4; block++) {
        auto value = distribution(entropy);
        for (int digit = 0; digit < 8; digit++) {
            name.push_back(digits[value & 0xf]);
            value >>= 4;
        }
    }
    name += ".run";
    return name;
}

std::error_code file_error(int error) {
    return error != 0 ? std::error_code{error, std::generic_category()}
                      : std::make_error_code(std::errc::io_error);
}

}

std::size_t path_charge_bytes(std::size_t path_length) noexcept {
    return path_length + 1 + allocation_slack_bytes;
}

std::size_t resolved_directory_length(const std::filesystem::path& directory) {
    std::error_code error;
    const auto resolved = std::filesystem::weakly_canonical(directory, error);
    return (error ? std::filesystem::absolute(directory) : resolved).native().size();
}

std::size_t open_run_file_limit() {
    std::size_t descriptors = 1024;
#if defined(_WIN32)
    descriptors = static_cast<std::size_t>(std::max(0, _getmaxstdio()));
#else
    rlimit limits{};
    if (getrlimit(RLIMIT_NOFILE, &limits) == 0 && limits.rlim_cur != RLIM_INFINITY) {
        descriptors = static_cast<std::size_t>(limits.rlim_cur);
    }
#endif
    constexpr std::size_t reserved = 16;
    return std::max<std::size_t>(2, (descriptors > reserved ? descriptors - reserved : 0) / 4);
}

TempRunFile TempRunFile::create(const std::filesystem::path& directory) {
    if (directory.empty() || directory.native().find(std::filesystem::path::value_type{}) !=
                             std::filesystem::path::string_type::npos) {
        throw std::invalid_argument("Temporary run directory must be nonempty and contain no NUL");
    }
    const auto parent = std::filesystem::canonical(directory);
    if (!std::filesystem::is_directory(parent)) {
        throw std::filesystem::filesystem_error(
            "Temporary run parent is not a directory", parent,
            std::make_error_code(std::errc::not_a_directory));
    }

    // Names are independent of query data seeds.
    // Exclusive creation is the collision guard.
    std::random_device entropy;
    constexpr int max_attempts = 64;
    for (int attempt = 0; attempt < max_attempts; attempt++) {
        auto candidate = parent / unique_name(entropy);
        errno = 0;
#ifdef _WIN32
        std::FILE* stream = ::_wfopen(candidate.c_str(), L"wbx");
#else
        std::FILE* stream = std::fopen(candidate.c_str(), "wbx");
#endif
        if (!stream) {
            const int error = errno;
            if (error == EEXIST) {
                continue;
            }
            throw std::filesystem::filesystem_error(
                "Cannot create temporary run", candidate, file_error(error));
        }

        // Install ownership without allocation before any operation can throw.
        TempRunFile result{std::move(candidate)};
        errno = 0;
        if (std::fclose(stream) != 0) {
            const int error = errno;
            throw std::filesystem::filesystem_error(
                "Cannot close newly created temporary run", result.path_, file_error(error));
        }
        return result;
    }
    throw std::filesystem::filesystem_error(
        "Temporary run name collision limit reached", parent,
        std::make_error_code(std::errc::file_exists));
}

TempRunFile::TempRunFile(std::filesystem::path&& path) noexcept {
    path_.swap(path);
}

TempRunFile::TempRunFile(TempRunFile&& other) noexcept {
    path_.swap(other.path_);
}

TempRunFile& TempRunFile::operator=(TempRunFile&& other) {
    if (this != &other) {
        remove();
        path_.swap(other.path_);
    }
    return *this;
}

TempRunFile::~TempRunFile() noexcept {
    try {
        remove();
    } catch (...) {
        // Explicit remove() reports failures, but destruction cannot propagate them.
    }
}

const std::filesystem::path& TempRunFile::path() const noexcept {
    return path_;
}

void TempRunFile::remove() {
    if (path_.empty()) {
        return;
    }
    std::filesystem::remove(path_);
    path_.clear();
}

std::filesystem::path TempRunFile::release() noexcept {
    return std::exchange(path_, {});
}

}
