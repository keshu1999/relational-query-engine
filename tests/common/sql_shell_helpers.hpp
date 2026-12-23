#ifndef RQE_TESTS_COMMON_SQL_SHELL_HELPERS_HPP
#define RQE_TESTS_COMMON_SQL_SHELL_HELPERS_HPP

#include "rqe/sql/shell.hpp"

#include <cstddef>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string>

namespace rqe::test::shell {

struct Outcome {
    int code = 0;
    std::string out;
    std::string err;
};

// Runs a script through the shell in this process, as `Test.exe sql` would read it from a pipe.
inline Outcome run(const std::filesystem::path& root, const std::string& script, std::size_t memory = 64 * 1024 * 1024,
            bool hash = false, bool witnessed = true) {
    rqe::sql::ShellOptions options;
    options.session.data_root = root / "data";
    options.session.memory_bytes = memory;
    options.session.hash_joins = hash;
    options.session.witnessed = witnessed;
    std::istringstream in{script};
    std::ostringstream out;
    std::ostringstream err;
    Outcome outcome;
    outcome.code = rqe::sql::run_shell(options, in, out, err);
    outcome.out = out.str();
    outcome.err = err.str();
    return outcome;
}

inline void write(const std::filesystem::path& path, const std::string& text) {
    std::ofstream out{path, std::ios::binary};
    out << text;
}

inline std::string quoted(const std::filesystem::path& path) {
    return "'" + path.string() + "'";
}

inline void require_output(const Outcome& outcome, const std::string& expected, const char* message) {
    if (outcome.code != 0 || outcome.out != expected) {
        throw std::runtime_error(std::string{message} + "\nexpected:\n" + expected + "got:\n" + outcome.out + outcome.err);
    }
}

inline void require_error(const Outcome& outcome, const std::string& reason, const char* message) {
    if (outcome.code != 1 || outcome.err.find(reason) == std::string::npos) {
        throw std::runtime_error(std::string{message} + "\nexpected an error with: " + reason + "\ngot:\n" + outcome.out +
                                 outcome.err);
    }
}

inline std::string file_bytes(const std::filesystem::path& path) {
    std::ifstream in{path, std::ios::binary};
    std::ostringstream bytes;
    bytes << in.rdbuf();
    return bytes.str();
}

}

#endif
