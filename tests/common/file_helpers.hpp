#ifndef RQE_TESTS_COMMON_FILE_HELPERS_HPP
#define RQE_TESTS_COMMON_FILE_HELPERS_HPP

#include <cstdio>
#include <filesystem>
#include <random>
#include <stdexcept>
#include <string>

namespace rqe::test {

// Each test owns a separate directory, so cleanup never targets the shared temp root.
// Names have a fixed width, because sorts charge each run for its path and a varying length would vary small-budget results.
class TemporaryDirectory {
public:
    TemporaryDirectory() {
        const auto parent = std::filesystem::canonical(std::filesystem::temp_directory_path());
        std::random_device entropy;
        for (int attempt = 0; attempt < 64; attempt++) {
            char name[32];
            std::snprintf(name, sizeof name, "rqe-test-%08x%08x", static_cast<unsigned>(entropy()),
                          static_cast<unsigned>(entropy()));
            auto candidate = parent / name;
            if (std::filesystem::create_directory(candidate)) {
                path_.swap(candidate);
                return;
            }
        }
        throw std::runtime_error("Cannot create isolated test directory");
    }

    TemporaryDirectory(const TemporaryDirectory&) = delete;
    TemporaryDirectory& operator=(const TemporaryDirectory&) = delete;

    ~TemporaryDirectory() noexcept {
        try {
            std::filesystem::remove_all(path_);
        } catch (...) {
        }
    }

    const std::filesystem::path& path() const noexcept {
        return path_;
    }

private:
    std::filesystem::path path_;
};

}

#endif
