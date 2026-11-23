#ifndef RQE_STORAGE_RUN_FILE_HPP
#define RQE_STORAGE_RUN_FILE_HPP

#include "rqe/data/row.hpp"
#include "rqe/data/schema.hpp"
#include "rqe/execution/execution_context.hpp"
#include "rqe/sort/sort_key.hpp"
#include "rqe/storage/temp_run_file.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>

namespace rqe {

struct RunFileInfo {
    std::uint64_t row_count = 0;
    std::uint64_t encoded_bytes = 0;
    std::uint64_t file_bytes = 0;
};

// Complete v2 file bytes, including its header and footer.
// Supply validated RowCodec sizes for individual rows.
class RunFileSize {
public:
    explicit RunFileSize(const Schema& schema);
    void add_record(std::uint64_t encoded_bytes);
    [[nodiscard]] static std::uint64_t for_rows(const Schema& schema, std::span<const Row> rows);
    // Adds only the record region of a finished run of the same schema.
    // Exact for concatenation or plain merging, an upper bound when GroupReducer combines partials.
    void add_run(const RunFileInfo& finished);
    // Checks v2 framing and aggregate length limits for this column count.
    // TierRun::merge_size also checks each finished input's column types and nullability.
    void validate_totals(const RunFileInfo& finished) const;
    [[nodiscard]] std::uint64_t bytes() const noexcept { return bytes_; }

private:
    std::uint64_t envelope_;
    std::uint64_t bytes_;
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
    friend class TierRunWriter;
    RunWriter(const TempRunFile& file, const Schema& schema, const RunIO& io, std::size_t buffer_bytes);
    void append_checked(const Row& row, std::size_t offset, RunFileSize* size, std::uint64_t ceiling);
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Blocks that the inputs of read-ahead merges read, and the forecasting behind them.
struct ReadAheadMetrics {
    // Blocks read when an input needed them, including each input's first.
    std::uint64_t demand_blocks = 0;
    // Blocks read ahead on the background thread and then used.
    std::uint64_t prefetched_blocks = 0;
    // Prefetched blocks still being read when their input needed them, and the seconds spent waiting for them.
    std::uint64_t prefetch_waits = 0;
    double prefetch_wait_seconds = 0;
    // Key comparisons that chose which input to read ahead for, counted apart from the merge's own.
    std::uint64_t forecast_comparisons = 0;
};

// Spare buffers and a background thread that the run readers of one merge share.
// Whenever a spare is free, it reads the next block of the input whose buffered rows end with the smallest key, since that input empties first.
// The readers and this object belong to one thread, and the background thread touches only a file whose reader waits for it.
class ReadAhead {
public:
    // Splits the memory planned for inputs buffers of planned_buffer_bytes into one smaller buffer per input and spare_buffers spares.
    // The buffers, their headers, and this object's bookkeeping stay within that plan, and the spares and bookkeeping are charged to the budget.
    // Throws invalid_argument when the split leaves no buffer.
    // The schema and key must outlive this object, whose readers must all close before it is destroyed.
    ReadAhead(const Schema& schema, const SortKey& key, ExecutionContext& context,
              std::size_t inputs, std::size_t planned_buffer_bytes, std::size_t spare_buffers);
    ~ReadAhead();
    ReadAhead(const ReadAhead&) = delete;
    ReadAhead& operator=(const ReadAhead&) = delete;

    // The buffer each input and spare gets from that split, or 0 when the plan leaves none.
    [[nodiscard]] static std::size_t split_buffer_bytes(std::size_t inputs, std::size_t planned_buffer_bytes,
                                                        std::size_t spare_buffers) noexcept;
    // Bytes the bookkeeping takes beside the buffers.
    [[nodiscard]] static std::size_t bookkeeping_bytes(std::size_t inputs, std::size_t spare_buffers) noexcept;

    // Starts reading ahead once every input holds its first block, so the first forecasts see them all.
    void start();
    // Tells read-ahead that one input read its last block, so it frees the spares that would hold more than reading on demand for the inputs left.
    void finish_input() noexcept;
    [[nodiscard]] std::size_t buffer_bytes() const noexcept;
    // The spares it started with, some of which it may have freed since.
    [[nodiscard]] std::size_t spare_buffers() const noexcept;
    [[nodiscard]] const ReadAheadMetrics& metrics() const noexcept;

private:
    friend class RunReader;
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
    // Reads as input index of a merge whose blocks read_ahead reads ahead, in buffers of its size.
    // A reader beyond the inputs read_ahead was made for reads each block when it needs it.
    RunReader(const std::filesystem::path& path, const Schema& schema,
              ExecutionContext& context, ReadAhead& read_ahead, std::size_t index);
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
    friend struct TierRunReader;
    RunReader(const std::filesystem::path& path, const Schema& schema, const RunIO& io, std::size_t buffer_bytes);
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}

#endif
