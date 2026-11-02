#include "rqe/operator/file_scan.hpp"
#include "rqe/data/row.hpp"
#include "rqe/execution/execution_context.hpp"
#include "rqe/storage/run_file.hpp"

#include <limits>
#include <stdexcept>
#include <utility>

namespace rqe {

namespace {

class FileScanIterator final : public Iterator {
public:
    FileScanIterator(Schema schema, std::filesystem::path input, std::size_t buffer_bytes,
                     std::optional<std::uint64_t> row_limit, ExecutionContext& context)
        : schema_(std::move(schema)), input_(std::move(input)), buffer_bytes_(buffer_bytes),
          row_limit_(row_limit), context_(context) {}

    void open() override {
        if (is_open_) {
            throw std::logic_error("File scan iterator is already open");
        }
        auto reader = std::make_unique<RunReader>(input_, schema_, context_, buffer_bytes_);
        reader_ = std::move(reader);
        emitted_ = 0;
        failed_ = exhausted_ = false;
        is_open_ = true;
    }

    bool next(Row& output) override {
        if (!is_open_ || failed_) {
            throw std::logic_error("File scan iterator is closed or failed");
        }
        if (exhausted_) {
            return false;
        }
        try {
            if (row_limit_ && emitted_ == *row_limit_) {
                reader_->close();
                reader_.reset();
                exhausted_ = true;
                return false;
            }
            Row candidate;
            if (!reader_->next(candidate)) {
                reader_.reset();
                exhausted_ = true;
                return false;
            }
            if (emitted_ == std::numeric_limits<std::uint64_t>::max() ||
                context_.stats().rows_scanned == std::numeric_limits<std::uint64_t>::max()) {
                throw std::overflow_error("File scan row counter overflow");
            }
            output = std::move(candidate);
            emitted_++;
            context_.stats().rows_scanned++;
            return true;
        } catch (...) {
            failed_ = true;
            reader_.reset();
            throw;
        }
    }

    void close() override {
        is_open_ = failed_ = exhausted_ = false;
        emitted_ = 0;
        auto reader = std::move(reader_);
        if (reader) {
            reader->close();
        }
    }

private:
    Schema schema_;
    std::filesystem::path input_;
    std::size_t buffer_bytes_;
    std::optional<std::uint64_t> row_limit_;
    ExecutionContext& context_;
    std::unique_ptr<RunReader> reader_;
    std::uint64_t emitted_ = 0;
    bool is_open_ = false;
    bool exhausted_ = false;
    bool failed_ = false;
};

}

FileScanPlan::FileScanPlan(Schema schema, std::filesystem::path input, std::size_t buffer_bytes,
                           std::optional<std::uint64_t> row_limit)
    : schema_(std::move(schema)), buffer_bytes_(buffer_bytes), row_limit_(row_limit) {
    if (input.empty() || buffer_bytes == 0 ||
        input.native().find(std::filesystem::path::value_type{}) != std::filesystem::path::string_type::npos) {
        throw std::invalid_argument("FileScan requires a nonempty path without NUL and a positive buffer size");
    }
    // Anchor the path without changing symlink/.. semantics.
    input_ = std::filesystem::absolute(input);
}

const Schema& FileScanPlan::schema() const noexcept { return schema_; }

std::unique_ptr<Iterator> FileScanPlan::make_iterator(ExecutionContext& context) const {
    return std::make_unique<FileScanIterator>(schema_, input_, buffer_bytes_, row_limit_, context);
}

}
