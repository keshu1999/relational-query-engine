#ifndef RQE_STORAGE_RESULT_WRITER_HPP
#define RQE_STORAGE_RESULT_WRITER_HPP

#include "rqe/execution/plan.hpp"
#include "rqe/storage/run_file.hpp"

#include <cstddef>
#include <filesystem>

namespace rqe {

// Resolves a new output file inside an existing directory, refusing a name that already exists, for write_result and write_csv.
[[nodiscard]] std::filesystem::path checked_destination(const std::filesystem::path& destination);

// Streams to a staging file and publishes it only after successful EOF, close and finish.
// Requires an existing parent, a new destination and hard-link support.
// Cleanup is best-effort, and publication does not guarantee crash durability.
[[nodiscard]] RunFileInfo write_result(
    const Plan& plan,
    const std::filesystem::path& destination,
    ExecutionContext& context, std::size_t buffer_bytes
);

}

#endif
