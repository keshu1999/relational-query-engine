#ifndef RQE_STORAGE_CSV_HPP
#define RQE_STORAGE_CSV_HPP

#include "rqe/data/row.hpp"
#include "rqe/data/schema.hpp"
#include "rqe/execution/execution_context.hpp"
#include "rqe/execution/plan.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <ostream>

namespace rqe {

// CSV follows RFC 4180: a quoted field may hold the delimiter, line breaks, and quotes doubled as "".
// An empty unquoted field is NULL, while "" is an empty string.
struct CsvOptions {
    char delimiter = ',';
    // The first record names the columns, which must match the schema when reading.
    bool header = true;
};

// Throws invalid_argument for a delimiter CSV cannot use, a quote or a line break, so readers and writers accept the same options.
void check_csv_options(const CsvOptions& options);

// Fields are quoted only when they are an empty string or hold the delimiter, a quote, or a line break.
// Doubles use the shortest form that reads back to the same value.
// Streams the plan's rows to a new CSV file and returns the number of rows written.
// Like write_result, it publishes the file only after the plan reaches its end and never replaces an existing file.
[[nodiscard]] std::uint64_t write_csv(const Plan& plan, const std::filesystem::path& destination,
                                      ExecutionContext& context, const CsvOptions& options = {},
                                      std::size_t buffer_bytes = 65536);

// Streams the plan's rows as CSV to an output stream through a budgeted buffer.
// Throws runtime_error when the stream rejects a write, so a lost result is never reported as success.
[[nodiscard]] std::uint64_t write_csv(const Plan& plan, std::ostream& out, ExecutionContext& context,
                                      const CsvOptions& options = {}, std::size_t buffer_bytes = 65536);

}

#endif
