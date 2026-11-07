#ifndef RQE_TESTS_COMMON_RUN_FILE_HELPERS_HPP
#define RQE_TESTS_COMMON_RUN_FILE_HELPERS_HPP

#include "rqe/storage/run_file.hpp"
#include "rqe/execution/execution_context.hpp"

#include <cstddef>
#include <span>

namespace rqe::test {

// For small caller-owned fixtures only.
// Real result paths use streaming sinks.
inline void write_run_fixture(const TempRunFile& file, const Schema& schema,
                              std::span<const Row> rows, std::size_t buffer_bytes = 8) {
    ExecutionContext context{ExecutionOptions{1024 * 1024, file.path().parent_path(), 42, false}};
    RunWriter writer{file, schema, context, buffer_bytes};
    for (const auto& row : rows) {
        writer.append(row);
    }
    (void)writer.finish();
}

}

#endif
