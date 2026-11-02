#include "rqe/operator/sort.hpp"
#include "rqe/data/schema.hpp"
#include "rqe/execution/execution_context.hpp"
#include "rqe/sort/loser_tree.hpp"
#include "rqe/sort/merge_sort.hpp"
#include "rqe/sort/run.hpp"
#include "rqe/storage/run_file.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace rqe {

namespace {

class RunReaderSource final : public MergeSource {
public:
    RunReaderSource(const std::filesystem::path& path, const Schema& schema,
                    ExecutionContext& context, std::size_t buffer_bytes)
        : reader_(path, schema, context, buffer_bytes) {}

    bool next(Row& output) override { return reader_.next(output); }

private:
    RunReader reader_;
};

class SortIterator final : public Iterator {
public:
    SortIterator(std::unique_ptr<Iterator> child, Schema schema, SortKey key,
                 ExecutionContext& context)
        : child_(std::move(child)),
          schema_(std::move(schema)),
          comparator_(schema_, std::move(key), context.stats()),
          context_(context),
          rows_(BudgetAllocator<Row>{context.memory()}) { }

    void open() override {
        if (is_open_) {
            throw std::logic_error("Sort iterator is already open");
        }

        try {
            child_->open();

            const std::size_t limit = context_.memory().limit_bytes();
            const std::size_t io_buffer_bytes = (limit >= 1024 * 1024) ? 256 * 1024 : (limit / 4 > 0 ? limit / 4 : 1);
            const std::size_t safe_headroom_bytes = (limit >= 1024 * 1024) ? 16384 : (limit / 8 > 0 ? limit / 8 : 1);

            Row row;
            bool has_next = child_->next(row);

            while (has_next) {
                std::size_t next_capacity = rows_.capacity();
                if (rows_.size() == next_capacity) {
                    next_capacity = next_capacity == 0 ? 1 : next_capacity * 2;
                }
                const std::size_t capacity_growth = (next_capacity - rows_.capacity()) * sizeof(Row);
                const std::size_t scratch_bytes = (rows_.size() + 1) * sizeof(Row);
                const std::size_t required = scratch_bytes + io_buffer_bytes + safe_headroom_bytes + capacity_growth;

                if (context_.memory().remaining_bytes() < required) {
                    if (rows_.empty()) {
                        throw std::bad_alloc();
                    }
                    spill_current_batch(io_buffer_bytes);
                    continue;
                }

                rows_.push_back(std::move(row));
                has_next = child_->next(row);
            }

            child_->close();

            if (runs_.empty()) {
                stable_merge_sort(rows_, comparator_);
            } else {
                if (!rows_.empty()) {
                    spill_current_batch(io_buffer_bytes);
                }
                start_merge(io_buffer_bytes, safe_headroom_bytes);
            }

            position_ = 0;
            is_open_ = true;
        } catch (...) {
            try {
                child_->close();
            } catch (...) {
            }
            merge_.reset();
            release_rows();
            runs_.clear();
            throw;
        }
    }

    bool next(Row& output) override {
        if (!is_open_) {
            throw std::logic_error("Sort iterator is not open");
        }
        if (merge_) {
            return merge_->next(output);
        }
        if (position_ == rows_.size()) {
            return false;
        }
        output = std::move(rows_[position_]);
        position_++;
        return true;
    }

    void close() override {
        merge_.reset();
        release_rows();
        runs_.clear();
        is_open_ = false;
    }

private:
    void spill_current_batch(std::size_t io_buffer_bytes) {
        stable_merge_sort(rows_, comparator_);

        auto file = TempRunFile::create(context_.options().temporary_directory);
        RunWriter writer(file, schema_, context_, io_buffer_bytes);

        for (const auto& r : rows_) {
            writer.append(r);
        }

        runs_.emplace_back(std::move(file), writer.finish());
        release_rows();
    }

    // Average encoded row size across runs; a planning estimate, not a bound.
    [[nodiscard]] std::size_t estimated_row_bytes() const {
        std::uint64_t estimate = 0;
        for (const auto& run : runs_) {
            if (run.info.row_count > 0) {
                estimate = std::max(
                    estimate,
                    (run.info.encoded_bytes + run.info.row_count - 1) / run.info.row_count);
            }
        }
        return static_cast<std::size_t>(estimate);
    }

    // Largest number of simultaneous run readers the remaining budget allows.
    // Each reader costs its buffer plus one live decoded row; the fixed part covers headroom, decode staging and an optional intermediate-run writer.
    [[nodiscard]] std::size_t permitted_fan_in(std::size_t buffer_bytes,
                                               std::size_t headroom_bytes,
                                               bool with_writer) const {
        const std::size_t row_estimate = estimated_row_bytes();
        const std::size_t remaining = context_.memory().remaining_bytes();
        const std::size_t fixed =
            headroom_bytes + 2 * row_estimate + (with_writer ? buffer_bytes : 0);
        if (remaining <= fixed) {
            return 0;
        }
        return (remaining - fixed) / (buffer_bytes + 2 * row_estimate);
    }

    // Merges as few runs as possible first so later merges use full fan-in, choosing the contiguous window with the fewest bytes to limit rewrites.
    // Only adjacent runs may merge: tie order across runs is their position.
    [[nodiscard]] std::pair<std::size_t, std::size_t> choose_window(
        std::size_t intermediate_fan_in, std::size_t final_fan_in) const {
        const std::size_t excess = runs_.size() - final_fan_in;
        std::size_t width = excess % (intermediate_fan_in - 1) + 1;
        if (width < 2) {
            width = intermediate_fan_in;
        }
        width = std::min(width, runs_.size());

        std::size_t best_begin = 0;
        std::uint64_t best_bytes = std::numeric_limits<std::uint64_t>::max();
        for (std::size_t begin = 0; begin + width <= runs_.size(); begin++) {
            std::uint64_t total = 0;
            for (std::size_t i = begin; i < begin + width; i++) {
                total += runs_[i].info.file_bytes;
            }
            if (total < best_bytes) {
                best_bytes = total;
                best_begin = begin;
            }
        }
        return {best_begin, width};
    }

    void merge_window(std::size_t begin, std::size_t width, std::size_t io_buffer_bytes) {
        auto file = TempRunFile::create(context_.options().temporary_directory);
        RunWriter writer(file, schema_, context_, io_buffer_bytes);
        {
            std::vector<std::unique_ptr<MergeSource>> sources;
            sources.reserve(width);
            for (std::size_t i = begin; i < begin + width; i++) {
                sources.push_back(std::make_unique<RunReaderSource>(
                    runs_[i].file.path(), schema_, context_, io_buffer_bytes));
            }
            LoserTree tree{std::move(sources), comparator_, context_.memory()};
            Row row;
            while (tree.next(row)) {
                writer.append(row);
            }
        }
        RunDescriptor merged{std::move(file), writer.finish()};

        const auto first = runs_.begin() + static_cast<std::ptrdiff_t>(begin);
        runs_.erase(first, first + static_cast<std::ptrdiff_t>(width));
        runs_.insert(runs_.begin() + static_cast<std::ptrdiff_t>(begin), std::move(merged));
    }

    void start_merge(std::size_t io_buffer_bytes, std::size_t headroom_bytes) {
        // Degrade gracefully: shrink merge I/O buffers instead of failing when the default buffer size cannot support the required fan-in.
        std::size_t buffer = io_buffer_bytes;
        while (buffer > 64 && permitted_fan_in(buffer, headroom_bytes, false) < 2) {
            buffer /= 2;
        }
        std::size_t final_fan_in = permitted_fan_in(buffer, headroom_bytes, false);
        if (final_fan_in < 2) {
            throw std::bad_alloc();
        }

        if (runs_.size() > final_fan_in) {
            while (buffer > 64 && permitted_fan_in(buffer, headroom_bytes, true) < 2) {
                buffer /= 2;
            }
            const std::size_t intermediate_fan_in =
                permitted_fan_in(buffer, headroom_bytes, true);
            if (intermediate_fan_in < 2) {
                throw std::bad_alloc();
            }
            final_fan_in = permitted_fan_in(buffer, headroom_bytes, false);
            while (runs_.size() > final_fan_in) {
                const auto [begin, width] = choose_window(intermediate_fan_in, final_fan_in);
                merge_window(begin, width, buffer);
            }
        }

        std::vector<std::unique_ptr<MergeSource>> sources;
        sources.reserve(runs_.size());
        for (const auto& run : runs_) {
            sources.push_back(std::make_unique<RunReaderSource>(
                run.file.path(), schema_, context_, buffer));
        }
        merge_ = std::make_unique<LoserTree>(std::move(sources), comparator_, context_.memory());
    }

    void release_rows() noexcept {
        BudgetedRows empty{rows_.get_allocator()};
        rows_.swap(empty);
        position_ = 0;
    }

    std::unique_ptr<Iterator> child_;
    Schema schema_;
    RowComparator comparator_;
    ExecutionContext& context_;
    BudgetedRows rows_;
    std::vector<RunDescriptor> runs_;
    std::unique_ptr<LoserTree> merge_;
    std::size_t position_ = 0;
    bool is_open_ = false;
};

}

SortPlan::SortPlan(std::unique_ptr<Plan> child, SortKey key)
    : child_(std::move(child)), key_(std::move(key)) {

    if (!child_) {
        throw std::invalid_argument("SortPlan requires a child plan");
    }

    for (const auto& column : key_) {
        if (column.index >= child_->schema().column_count()) {
            throw std::invalid_argument(
                "Sort key column index out of range: " +
                std::to_string(column.index));
        }
    }
}

const Schema& SortPlan::schema() const noexcept {
    return child_->schema();
}

std::unique_ptr<Iterator> SortPlan::make_iterator(ExecutionContext& context) const {
    auto child = child_->make_iterator(context);
    if (!child) {
        throw std::logic_error("Sort child plan returned a null iterator");
    }
    return std::make_unique<SortIterator>(std::move(child), child_->schema(), key_, context);
}

}
