#ifndef RQE_STORAGE_RUN_FILE_HPP
#define RQE_STORAGE_RUN_FILE_HPP

#include "rqe/data/row.hpp"
#include "rqe/data/schema.hpp"
#include "rqe/execution/execution_context.hpp"
#include "rqe/storage/temp_run_file.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>

namespace rqe {

struct RunFileInfo {
    std::uint64_t row_count = 0;
    std::uint64_t encoded_bytes = 0;
    std::uint64_t file_bytes = 0;
};

// Requires an empty temporary file; its owner and context must outlive the writer.
// External file mutation is unsupported.
// Buffers/encoded rows use the context budget; schema/path/stdio metadata do not.
class RunWriter {
public:
    RunWriter(const TempRunFile& file, const Schema& schema,
              ExecutionContext& context, std::size_t buffer_bytes);
    ~RunWriter();
    RunWriter(const RunWriter&) = delete;
    RunWriter& operator=(const RunWriter&) = delete;

    // A failed append/finish makes this writer terminal and releases its buffers.
    void append(const Row& row);
    // Writes the required footer, flushes and closes, and is idempotent after success.
    // This is checked completion, not an fsync/durability guarantee.
    [[nodiscard]] RunFileInfo finish();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Caller keeps the file immutable/alive and context alive throughout reading.
// Errors: invalid_argument (format), filesystem_error (I/O), bad_alloc (budget).
class RunReader {
public:
    RunReader(const std::filesystem::path& path, const Schema& schema,
              ExecutionContext& context, std::size_t buffer_bytes);
    ~RunReader();
    RunReader(const RunReader&) = delete;
    RunReader& operator=(const RunReader&) = delete;

    // Preserves output on EOF or failure, and repeated normal EOF returns false.
    // EOF verifies the footer, counts and trailing bytes, then releases the file and buffers.
    // A failure is terminal, and an explicit close() also makes next() invalid.
    [[nodiscard]] bool next(Row& output);
    void close();
    // Running totals, fully verified only at EOF; file_bytes is the size at open.
    [[nodiscard]] const RunFileInfo& info() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}

#endif
