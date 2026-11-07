#ifndef RQE_TESTS_COMMON_FILE_HELPERS_HPP
#define RQE_TESTS_COMMON_FILE_HELPERS_HPP

#include <filesystem>
#include <random>
#include <stdexcept>
#include <string>

namespace rqe::test {

// Each test owns a separate directory, so cleanup never targets the shared temp root.
class TemporaryDirectory {
public:
    TemporaryDirectory() {
        const auto parent = std::filesystem::canonical(std::filesystem::temp_directory_path());
        std::random_device entropy;
        for (int attempt = 0; attempt < 64; attempt++) {
            auto candidate = parent / ("rqe-test-" + std::to_string(entropy()) + "-" +
                                        std::to_string(entropy()));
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
