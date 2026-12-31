#include "rqe/storage/csv.hpp"
#include "rqe/execution/budget_allocator.hpp"
#include "rqe/execution/interrupt.hpp"
#include "rqe/storage/failure.hpp"
#include "rqe/storage/result_writer.hpp"
#include "rqe/storage/publish_file.hpp"
#include "rqe/storage/temp_run_file.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstdio>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <variant>

namespace rqe {

namespace {

template <typename Text>
void append_text(Text& out, std::string_view text, char delimiter) {
    bool quote = text.empty();
    for (const char c : text) {
        quote = quote || c == delimiter || c == '"' || c == '\n' || c == '\r';
    }
    if (!quote) {
        out.append(text.data(), text.size());
        return;
    }
    out.push_back('"');
    for (const char c : text) {
        if (c == '"') {
            out.push_back('"');
        }
        out.push_back(c);
    }
    out.push_back('"');
}

template <typename Text>
void append_value(Text& out, const Value& value, char delimiter) {
    if (value.is_null()) {
        return;
    }
    std::array<char, 32> digits{};
    std::string_view text;
    if (const auto* integer = std::get_if<std::int64_t>(&value.storage())) {
        const auto result = std::to_chars(digits.data(), digits.data() + digits.size(), *integer);
        text = {digits.data(), static_cast<std::size_t>(result.ptr - digits.data())};
    } else if (const auto* real = std::get_if<double>(&value.storage())) {
        const auto result = std::to_chars(digits.data(), digits.data() + digits.size(), *real);
        text = {digits.data(), static_cast<std::size_t>(result.ptr - digits.data())};
    } else if (const auto* flag = std::get_if<bool>(&value.storage())) {
        text = *flag ? "true" : "false";
    } else {
        const auto& string = std::get<ValueString>(value.storage());
        text = {string.data(), string.size()};
    }
    append_text(out, text, delimiter);
}

template <typename Text>
void append_record(Text& out, const Row& row, const CsvOptions& options) {
    for (std::size_t i = 0; i < row.column_count(); i++) {
        if (i > 0) {
            out.push_back(options.delimiter);
        }
        append_value(out, row.value(i), options.delimiter);
    }
}

template <typename Text>
void append_header(Text& out, const Schema& schema, const CsvOptions& options) {
    for (std::size_t i = 0; i < schema.column_count(); i++) {
        if (i > 0) {
            out.push_back(options.delimiter);
        }
        append_text(out, schema.column(i).name, options.delimiter);
    }
}

[[noreturn]] void io_error(const char* message, const std::filesystem::path& path, int error) {
    throw std::filesystem::filesystem_error(message, path,
        error ? std::error_code{error, std::generic_category()} : std::make_error_code(std::errc::io_error));
}

using Sink = std::function<void(std::string_view)>;

// A budgeted buffer that hands its bytes to the sink each time it fills, so a record longer than the buffer never makes it grow.
class SinkBuffer {
public:
    SinkBuffer(std::size_t capacity, MemoryBudget& memory, const Sink& sink)
        : bytes_(BudgetAllocator<char>{memory}), capacity_(capacity), sink_(sink) {
        bytes_.reserve(capacity_);
    }

    void push_back(char c) {
        if (bytes_.size() == capacity_) {
            flush();
        }
        bytes_.push_back(c);
    }

    void append(const char* data, std::size_t size) {
        while (size > 0) {
            if (bytes_.size() == capacity_) {
                flush();
            }
            const std::size_t part = std::min(size, capacity_ - bytes_.size());
            bytes_.append(data, part);
            data += part;
            size -= part;
        }
    }

    void flush() {
        if (!bytes_.empty()) {
            sink_({bytes_.data(), bytes_.size()});
            bytes_.clear();
        }
    }

private:
    ValueString bytes_;
    std::size_t capacity_;
    const Sink& sink_;
};

// Formats the plan's rows into a budgeted buffer of buffer_bytes and hands each full buffer to the sink.
// A failure still hands over the rows formatted before it, so a stream shows every row up to the failure.
std::uint64_t stream_csv(const Plan& plan, ExecutionContext& context, const CsvOptions& options,
                         std::size_t buffer_bytes, const Sink& sink) {
    if (buffer_bytes == 0) {
        throw std::invalid_argument("CSV writer requires a positive buffer size");
    }
    SinkBuffer buffer{buffer_bytes, context.memory(), sink};
    if (options.header) {
        append_header(buffer, plan.schema(), options);
        buffer.push_back('\n');
    }
    auto iterator = plan.make_iterator(context);
    if (!iterator) {
        throw std::logic_error("CSV writer child returned a null iterator");
    }
    std::uint64_t rows = 0;
    try {
        iterator->open();
        Row row;
        while (iterator->next(row)) {
            // Every row written checks for a pending interrupt, so rows a plan already holds in memory stop too.
            check_interrupt();
            append_record(buffer, row, options);
            buffer.push_back('\n');
            rows++;
        }
        iterator->close();
    } catch (...) {
        try {
            iterator->close();
        } catch (...) {
            // Preserve the original execution failure.
        }
        try {
            buffer.flush();
        } catch (...) {
            // The sink failing again must not replace the original failure.
        }
        throw;
    }
    buffer.flush();
    return rows;
}

}

void check_csv_options(const CsvOptions& options) {
    if (options.delimiter == '"' || options.delimiter == '\n' || options.delimiter == '\r') {
        throw std::invalid_argument("CSV delimiter cannot be a quote or a line break");
    }
}

std::uint64_t write_csv(const Plan& plan, const std::filesystem::path& destination, ExecutionContext& context,
                        const CsvOptions& options, std::size_t buffer_bytes) {
    check_csv_options(options);
    if (buffer_bytes == 0) {
        throw std::invalid_argument("CSV writer requires a positive buffer size");
    }
    const auto resolved = checked_destination(destination);
    auto staging = TempRunFile::create(resolved.parent_path());
    try {
        errno = 0;
#ifdef _WIN32
        std::unique_ptr<std::FILE, int (*)(std::FILE*)> file{::_wfopen(staging.path().c_str(), L"wb"), &std::fclose};
#else
        std::unique_ptr<std::FILE, int (*)(std::FILE*)> file{std::fopen(staging.path().c_str(), "wb"), &std::fclose};
#endif
        if (!file) {
            io_error("Cannot open CSV output", staging.path(), errno);
        }
        // The budgeted buffer replaces stdio's own, which would be memory outside the budget.
        if (std::setvbuf(file.get(), nullptr, _IONBF, 0) != 0) {
            io_error("Cannot disable implicit CSV buffering", staging.path(), errno);
        }
        const std::uint64_t rows = stream_csv(plan, context, options, buffer_bytes, [&](std::string_view bytes) {
            errno = 0;
            if (std::fwrite(bytes.data(), 1, bytes.size(), file.get()) != bytes.size()) {
                io_error("Cannot write CSV output", staging.path(), errno);
            }
            context.stats().bytes_written += bytes.size();
        });
        errno = 0;
        if (std::fclose(file.release()) != 0) {
            io_error("Cannot close CSV output", staging.path(), errno);
        }
        // The rows may end without another check, so the last one comes before the file appears.
        check_interrupt();
        // Publish atomically without replacing an existing destination, and leave the file under no other name.
        publish_new_file(staging.path(), resolved);
        return rows;
    } catch (...) {
        // The staged file is removed on any failure, and named in the error if the system refuses, since nothing else knows it is there.
        // That attempt is the last, so the file stays where the error says, instead of a later retry by its owner removing it.
        if (const std::error_code refusal = discard_file(staging.path())) {
            const std::filesystem::path left = staging.release();
            rethrow_adding(left_behind("staging file", left, refusal));
        }
        throw;
    }
}

std::uint64_t write_csv(const Plan& plan, std::ostream& out, ExecutionContext& context, const CsvOptions& options,
                        std::size_t buffer_bytes) {
    check_csv_options(options);
    const std::uint64_t rows = stream_csv(plan, context, options, buffer_bytes, [&](std::string_view bytes) {
        out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        // An output that stopped waiting for a reader because of an interrupt reports the interrupt.
        if (!out) {
            check_interrupt();
            throw std::runtime_error("Cannot write CSV output to the stream");
        }
    });
    if (!out.flush()) {
        check_interrupt();
        throw std::runtime_error("Cannot write CSV output to the stream");
    }
    return rows;
}

}
