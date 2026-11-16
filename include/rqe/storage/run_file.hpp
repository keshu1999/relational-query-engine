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

// Writes into an empty temporary file whose owner and context outlive the writer, and which nothing else mutates.
// Buffers, encoded rows and bookkeeping are charged to the context budget.
class RunWriter {
public:
    RunWriter(const TempRunFile& file, const Schema& schema,
              ExecutionContext& context, std::size_t buffer_bytes);
    ~RunWriter();
    RunWriter(const RunWriter&) = delete;
    RunWriter& operator=(const RunWriter&) = delete;

    // Bookkeeping charged while the file is open, for memory planning.
    [[nodiscard]] static std::size_t metadata_bytes(const Schema& schema, std::size_t path_length) noexcept;

    // A failed append/finish makes this writer terminal and releases its buffers.
    void append(const Row& row);
    // Also stores the row's key offset, the first key position where it differs from the row before it, which a sort's merge reads back.
    // Offsets of 255 or more, including the unknown offset std::size_t(-1), are stored as unknown.
    void append(const Row& row, std::size_t offset);
    // Writes the footer, flushes and closes.
    // It is idempotent after success, and since it does not fsync it gives no durability guarantee.
    [[nodiscard]] RunFileInfo finish();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// The file must stay unchanged and the context alive while reading.
// Buffers, decoded rows and bookkeeping are charged to the context budget.
// Errors: invalid_argument (format), filesystem_error (I/O), bad_alloc (budget).
class RunReader {
public:
    RunReader(const std::filesystem::path& path, const Schema& schema,
              ExecutionContext& context, std::size_t buffer_bytes);
    ~RunReader();
    RunReader(const RunReader&) = delete;
    RunReader& operator=(const RunReader&) = delete;

    // Bookkeeping charged while the file is open, for memory planning.
    [[nodiscard]] static std::size_t metadata_bytes(const Schema& schema, std::size_t path_length) noexcept;

    // Preserves output on EOF or failure, and repeated normal EOF returns false.
    // EOF verifies the footer, counts and trailing bytes, then releases the file and buffers.
    // A failure is terminal, and an explicit close() also makes next() invalid.
    [[nodiscard]] bool next(Row& output);
    // Also sets offset to the stored key offset, or std::size_t(-1) when the writer stored none.
    [[nodiscard]] bool next(Row& output, std::size_t& offset);
    void close();
    // Running totals, fully verified only at EOF.
    // file_bytes is the size at open.
    [[nodiscard]] const RunFileInfo& info() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}

#endif
