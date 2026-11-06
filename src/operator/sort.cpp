#include "rqe/operator/sort.hpp"
#include "rqe/data/schema.hpp"
#include "rqe/execution/execution_context.hpp"
#include "rqe/grouping/group_reducer.hpp"
#include "rqe/sort/loser_tree.hpp"
#include "rqe/sort/merge_sort.hpp"
#include "rqe/sort/run.hpp"
#include "rqe/sort/sort_metrics.hpp"
#include "rqe/storage/row_codec.hpp"
#include "rqe/storage/run_file.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace rqe {

namespace {

// Covers the budget's per-allocation header (24 bytes on this platform) with margin.
constexpr std::size_t allocation_slack_bytes = 64;
constexpr std::size_t minimum_buffer_bytes = 64;

class RunReaderSource final : public MergeSource {
public:
    RunReaderSource(const std::filesystem::path& path, const Schema& schema,
                    ExecutionContext& context, std::size_t buffer_bytes)
        : reader_(path, schema, context, buffer_bytes) {}

    bool next(Row& output) override { return reader_.next(output); }

private:
    RunReader reader_;
};

// With a reducer, every stored row is an intermediate row: the sort keeps, spills and merges intermediate rows and finalizes each group on output.
class SortIterator final : public Iterator {
public:
    SortIterator(std::unique_ptr<Iterator> child, std::shared_ptr<const GroupReducer> reducer,
                 Schema schema, SortKey key, ExecutionContext& context)
        : child_(std::move(child)),
          reducer_(std::move(reducer)),
          schema_(std::move(schema)),
          comparator_(schema_, std::move(key), context.stats()),
          context_(context),
          rows_(BudgetAllocator<Row>{context.memory()}),
          runs_(BudgetAllocator<RunDescriptor>{context.memory()}) {}

    void open() override {
        if (is_open_) {
            throw std::logic_error("Sort iterator is already open");
        }

        metrics_ = {};
        batch_largest_encoded_ = 0;
        largest_encoded_ = 0;
        batch_sorted_ = false;
        try {
            child_->open();

            const std::size_t limit = context_.memory().limit_bytes();
            const bool large_budget = limit >= 1024 * 1024;
            // I/O buffers take a sixteenth of the budget, capped at the 256 KiB SSD page, so most memory holds rows and merge inputs.
            const std::size_t io_buffer_bytes = std::clamp<std::size_t>(limit / 16, minimum_buffer_bytes, 256 * 1024);
            const std::size_t headroom_bytes = large_budget ? 16384 : std::max<std::size_t>(limit / 8, 1);
            // Run paths are canonical absolute paths, so until the first run exists this estimate adds room for the file name and resolved symlinks.
            path_length_ = std::filesystem::absolute(context_.options().temporary_directory).native().size() + 64;
            // Reaching this many runs, whose descriptors would take an eighth of the budget, merges some early.
            run_limit_ = std::max<std::size_t>(4, limit / 8 / (sizeof(RunDescriptor) + path_charge_bytes(path_length_)));

            Row row;
            bool has_next = pull(row);

            while (has_next) {
                std::size_t next_capacity = rows_.capacity();
                if (rows_.size() == next_capacity) {
                    next_capacity = next_capacity == 0 ? 1 : next_capacity * 2;
                }
                const std::size_t capacity_growth = (next_capacity - rows_.capacity()) * sizeof(Row);
                const std::size_t scratch_bytes = (rows_.size() + 1) * sizeof(Row);
                const std::size_t encoded = RowCodec::encoded_size(row, schema_);
                const std::size_t batch_largest_encoded = std::max(batch_largest_encoded_, encoded);
                // A lone row only needs the smallest writer buffer, because a spill shrinks the buffer to fit.
                const std::size_t writer_bytes = (rows_.empty() ? minimum_buffer_bytes : io_buffer_bytes) +
                                                 new_run_bytes();
                // Run formation only needs room for the child's next row, which it allocates before this check, so a sort started while other operators hold memory can still progress.
                const std::size_t cushion = std::min(headroom_bytes, 2 * decoded_row_bound(batch_largest_encoded));
                const std::size_t required = scratch_bytes + capacity_growth + writer_bytes + cushion +
                                             staging_bytes(batch_largest_encoded) + 2 * allocation_slack_bytes;

                if (context_.memory().remaining_bytes() < required) {
                    if (rows_.empty()) {
                        throw std::bad_alloc();
                    }
                    // Collapsing tied keys in memory lets the batch keep growing, so a grouping whose result fits in memory never spills.
                    if (reducer_ && collapse_in_memory()) {
                        continue;
                    }
                    spill_current_batch(io_buffer_bytes, headroom_bytes);
                    continue;
                }

                rows_.push_back(std::move(row));
                batch_sorted_ = false;
                batch_largest_encoded_ = batch_largest_encoded;
                largest_encoded_ = std::max(largest_encoded_, encoded);
                metrics_.input_rows++;
                has_next = pull(row);
            }

            child_->close();

            if (runs_.empty()) {
                sort_batch();
                metrics_.in_memory_rows = rows_.size();
            } else {
                if (!rows_.empty()) {
                    spill_current_batch(io_buffer_bytes, headroom_bytes);
                }
                start_merge(io_buffer_bytes, headroom_bytes);
            }

            context_.stats().sort_metrics.push_back(metrics_);
            metrics_index_ = context_.stats().sort_metrics.size() - 1;
            position_ = 0;
            is_open_ = true;
        } catch (...) {
            try {
                child_->close();
            } catch (...) {
            }
            merge_.reset();
            pending_.reset();
            release_rows();
            release_runs();
            throw;
        }
    }

    bool next(Row& output) override {
        if (!is_open_) {
            throw std::logic_error("Sort iterator is not open");
        }
        if (failed_) {
            throw std::logic_error("Sort iterator must be closed after a failure");
        }
        // A failure can leave a half-combined group or a half-advanced merge, so continuing would emit wrong rows.
        try {
            return next_row(output);
        } catch (...) {
            failed_ = true;
            throw;
        }
    }

    void close() override {
        merge_.reset();
        pending_.reset();
        release_rows();
        release_runs();
        is_open_ = false;
        failed_ = false;
    }

private:
    using RunList = std::vector<RunDescriptor, BudgetAllocator<RunDescriptor>>;

    bool next_row(Row& output) {
        if (merge_ && reducer_) {
            return next_group(output);
        }
        if (merge_) {
            if (!merge_->next(output)) {
                return false;
            }
            live_metrics().output_rows++;
            return true;
        }
        if (position_ == rows_.size()) {
            return false;
        }
        emit(output, std::move(rows_[position_]));
        position_++;
        return true;
    }

    bool pull(Row& row) {
        if (!child_->next(row)) {
            return false;
        }
        if (reducer_) {
            row = reducer_->initialize(std::move(row), context_.memory());
        }
        return true;
    }

    // The metrics entry registered by a successful open(), which next() keeps updating.
    SortMetrics& live_metrics() {
        return context_.stats().sort_metrics[metrics_index_];
    }

    void emit(Row& output, Row row) {
        output = reducer_ ? reducer_->finalize(std::move(row), context_.memory()) : std::move(row);
        live_metrics().output_rows++;
    }

    // Streams the final merge one group at a time, holding the group being combined until a different key arrives.
    bool next_group(Row& output) {
        Row row;
        while (merge_->next(row)) {
            if (!pending_) {
                pending_ = std::move(row);
                continue;
            }
            if (comparator_.compare(*pending_, row) == 0) {
                reducer_->combine(*pending_, std::move(row));
                live_metrics().collapsed_rows++;
                continue;
            }
            emit(output, std::exchange(*pending_, std::move(row)));
            return true;
        }
        if (!pending_) {
            return false;
        }
        Row group = std::move(*pending_);
        pending_.reset();
        emit(output, std::move(group));
        return true;
    }

    // Sorts the batch and, with a reducer, collapses its tied keys; a batch left sorted with nothing admitted since is skipped.
    void sort_batch() {
        if (batch_sorted_) {
            return;
        }
        stable_merge_sort(rows_, comparator_);
        if (reducer_) {
            collapse_sorted_batch();
        }
        batch_sorted_ = true;
    }

    // Absorbs each row into the earlier row it ties with, so Distinct keeps the first occurrence.
    void collapse_sorted_batch() {
        std::size_t kept = 0;
        for (std::size_t i = 0; i < rows_.size(); i++) {
            if (kept > 0 && comparator_.compare(rows_[kept - 1], rows_[i]) == 0) {
                reducer_->combine(rows_[kept - 1], std::move(rows_[i]));
                metrics_.collapsed_rows++;
            } else {
                if (kept != i) {
                    rows_[kept] = std::move(rows_[i]);
                }
                kept++;
            }
        }
        rows_.erase(rows_.begin() + static_cast<std::ptrdiff_t>(kept), rows_.end());
        if (reducer_->mode() == Grouping::Mode::Aggregate) {
            // Combining can grow a row, for example when a NULL sum takes a value or MIN and MAX keep values from different rows.
            batch_largest_encoded_ = 0;
            for (const auto& row : rows_) {
                batch_largest_encoded_ = std::max(batch_largest_encoded_, RowCodec::encoded_size(row, schema_));
            }
            largest_encoded_ = std::max(largest_encoded_, batch_largest_encoded_);
        }
    }

    // True when collapsing freed at least a quarter of the batch, which keeps the repeated sorting within a constant factor of one sort.
    bool collapse_in_memory() {
        if (batch_sorted_) {
            return false;
        }
        const std::size_t before = rows_.size();
        sort_batch();
        return rows_.size() <= before - before / 4;
    }

    void spill_current_batch(std::size_t io_buffer_bytes, std::size_t headroom_bytes) {
        sort_batch();
        // The run list grows first, so the writer buffer below is sized from what remains after it.
        if (runs_.size() == runs_.capacity()) {
            runs_.reserve(std::max(std::min<std::size_t>(16, run_limit_ + 1), 2 * runs_.capacity()));
        }

        // The incoming row is allocated before admission can check it, so a large one may occupy part of the writer's reserved buffer.
        // Shrinking the buffer then keeps the spill within budget instead of failing it.
        const std::size_t needed = staging_bytes(batch_largest_encoded_) + allocation_slack_bytes + new_run_bytes();
        std::size_t buffer = io_buffer_bytes;
        while (buffer > minimum_buffer_bytes && context_.memory().remaining_bytes() < buffer + needed) {
            buffer /= 2;
        }

        auto file = TempRunFile::create(context_.options().temporary_directory);
        path_length_ = file.path().native().size();
        auto charge = context_.memory().reserve(path_charge_bytes(path_length_));
        RunWriter writer(file, schema_, context_, buffer);

        for (const auto& row : rows_) {
            writer.append(row);
        }

        runs_.emplace_back(std::move(file), writer.finish(), std::move(charge));
        const auto& info = runs_.back().info;
        metrics_.record_initial_run({info.row_count, info.encoded_bytes});
        batch_largest_encoded_ = 0;
        batch_sorted_ = false;
        release_rows();
        if (runs_.size() >= run_limit_) {
            merge_early(run_limit_ / 2, io_buffer_bytes, headroom_bytes);
        }
    }

    // Charge for one run file's path string, which lives outside the budgeted allocators.
    [[nodiscard]] static std::size_t path_charge_bytes(std::size_t path_length) noexcept {
        return path_length + 1 + allocation_slack_bytes;
    }

    // Charges of one more run file while it is written: its writer's bookkeeping and its path.
    [[nodiscard]] std::size_t new_run_bytes() const noexcept {
        return RunWriter::metadata_bytes(schema_, path_length_) + path_charge_bytes(path_length_);
    }

    // Merges adjacent runs during run formation until at most target remain, which bounds the charged run descriptors.
    // It is an optimization, so when operators beside this sort leave too little memory even for a two-way merge it stops and retries after a later spill.
    void merge_early(std::size_t target, std::size_t io_buffer_bytes, std::size_t headroom_bytes) {
        std::size_t buffer = io_buffer_bytes;
        while (buffer > minimum_buffer_bytes && permitted_fan_in(buffer, headroom_bytes, true) < 2) {
            buffer /= 2;
        }
        while (runs_.size() > target) {
            const std::size_t fan_in = permitted_fan_in(buffer, headroom_bytes, true);
            if (fan_in < 2) {
                return;
            }
            const auto [begin, width] = choose_window(fan_in, target);
            merge_window(begin, width, buffer);
        }
    }

    // Budget charge of the buffer that encodes or decodes one row of this wire size.
    [[nodiscard]] static std::size_t staging_bytes(std::size_t encoded_bytes) {
        return encoded_bytes + allocation_slack_bytes;
    }

    // Upper bound on the budget charge of one decoded row of this wire size: its value array plus at most one allocation per column.
    [[nodiscard]] std::size_t decoded_row_bound(std::size_t encoded_bytes) const {
        return encoded_bytes + allocation_slack_bytes +
               schema_.column_count() * (sizeof(Value) + allocation_slack_bytes);
    }

    // Largest number of simultaneous run readers the remaining budget allows.
    // Sizes use the largest input row, not the average, so a planned merge cannot run out of memory partway through.
    // Each reader costs its buffer, its file bookkeeping, its current row and its tree slot; the consumer's output row is one of those rows.
    // The fixed part covers a cushion, decoding the next row, the writer and descriptor of an intermediate run, and with a reducer the group being combined, plus the consumer's previous row and the finalized row in the final merge.
    [[nodiscard]] std::size_t permitted_fan_in(std::size_t buffer_bytes,
                                               std::size_t headroom_bytes,
                                               bool with_writer) const {
        const std::size_t row_bound = decoded_row_bound(largest_encoded_);
        const std::size_t per_reader = buffer_bytes + allocation_slack_bytes + row_bound +
                                       LoserTree::bookkeeping_bytes(1) +
                                       RunReader::metadata_bytes(schema_, path_length_);
        const std::size_t grouping_rows = reducer_ ? (with_writer ? 1 : 3) : 0;
        // An intermediate merge runs inside open(), while nothing above the sort allocates, so it keeps a small cushion instead of the consumer's headroom.
        const std::size_t cushion = with_writer ? 4 * allocation_slack_bytes : headroom_bytes;
        const std::size_t fixed = cushion + row_bound + staging_bytes(largest_encoded_) +
                                  (with_writer ? buffer_bytes + allocation_slack_bytes + new_run_bytes() : 0) +
                                  grouping_rows * row_bound;
        const std::size_t remaining = context_.memory().remaining_bytes();
        if (remaining <= fixed) {
            return 0;
        }
        const std::size_t fan_in = (remaining - fixed) / per_reader;
        if (with_writer) {
            return fan_in;
        }
        // The final merge stays allocated while the consumer streams, so it takes half the spare memory and leaves the rest to operators above and beside it, such as a join's other sort.
        // It still takes a two-way merge whenever the whole budget allows one.
        return std::max(std::min<std::size_t>(fan_in, 2), fan_in / 2);
    }

    // Picks the next intermediate merge, whose width lets every later merge use the full fan-in.
    // Among windows of that width it takes the one with the fewest bytes, which limits rewriting.
    // Only adjacent runs may merge, because tie order across runs is their position.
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
        auto charge = context_.memory().reserve(path_charge_bytes(file.path().native().size()));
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
            std::optional<Row> pending;
            while (tree.next(row)) {
                if (!reducer_) {
                    writer.append(row);
                    continue;
                }
                if (pending && comparator_.compare(*pending, row) == 0) {
                    reducer_->combine(*pending, std::move(row));
                    metrics_.collapsed_rows++;
                    continue;
                }
                if (pending) {
                    append_merged(writer, *pending);
                }
                pending = std::move(row);
            }
            if (pending) {
                append_merged(writer, *pending);
            }
        }
        RunDescriptor merged{std::move(file), writer.finish(), std::move(charge)};
        metrics_.record_intermediate_merge({width, {merged.info.row_count, merged.info.encoded_bytes}});

        const auto first = runs_.begin() + static_cast<std::ptrdiff_t>(begin);
        runs_.erase(first, first + static_cast<std::ptrdiff_t>(width));
        runs_.insert(runs_.begin() + static_cast<std::ptrdiff_t>(begin), std::move(merged));
    }

    // A combined group can outgrow every input row, so later merge planning must see its size.
    void append_merged(RunWriter& writer, const Row& row) {
        if (reducer_->mode() == Grouping::Mode::Aggregate) {
            largest_encoded_ = std::max(largest_encoded_, RowCodec::encoded_size(row, schema_));
        }
        writer.append(row);
    }

    void start_merge(std::size_t io_buffer_bytes, std::size_t headroom_bytes) {
        // Smaller buffers raise the fan-in, so they shrink toward a 16 KiB floor while that can save merge passes.
        // The floor is near the modeled SSD's latency-bandwidth product of 20,000 bytes, below which latency dominates each transfer.
        // Below it they shrink only as far as a two-way merge needs, instead of failing.
        std::size_t buffer = io_buffer_bytes;
        const std::size_t page_floor = std::min<std::size_t>(io_buffer_bytes, 16 * 1024);
        while (buffer / 2 >= page_floor && permitted_fan_in(buffer, headroom_bytes, false) < runs_.size()) {
            buffer /= 2;
        }
        while (buffer > minimum_buffer_bytes && permitted_fan_in(buffer, headroom_bytes, false) < 2) {
            buffer /= 2;
        }
        std::size_t final_fan_in = permitted_fan_in(buffer, headroom_bytes, false);
        if (final_fan_in < 2) {
            throw std::bad_alloc();
        }

        if (runs_.size() > final_fan_in) {
            while (buffer > minimum_buffer_bytes && permitted_fan_in(buffer, headroom_bytes, true) < 2) {
                buffer /= 2;
            }
            // Fan-ins are recomputed after every merge, because combined groups can raise the largest row size.
            while (true) {
                const std::size_t intermediate_fan_in = permitted_fan_in(buffer, headroom_bytes, true);
                if (intermediate_fan_in < 2) {
                    throw std::bad_alloc();
                }
                final_fan_in = permitted_fan_in(buffer, headroom_bytes, false);
                if (runs_.size() <= final_fan_in) {
                    break;
                }
                const auto [begin, width] = choose_window(intermediate_fan_in, final_fan_in);
                merge_window(begin, width, buffer);
            }
        }

        metrics_.final_fan_in = runs_.size();
        metrics_.merge_buffer_bytes = buffer;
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

    // Drops every run and its file, and returns the run list's reserved capacity to the budget.
    void release_runs() noexcept {
        RunList empty{runs_.get_allocator()};
        runs_.swap(empty);
    }

    std::unique_ptr<Iterator> child_;
    std::shared_ptr<const GroupReducer> reducer_;
    Schema schema_;
    RowComparator comparator_;
    ExecutionContext& context_;
    BudgetedRows rows_;
    RunList runs_;
    std::unique_ptr<LoserTree> merge_;
    // The group the final merge is combining, in intermediate form.
    std::optional<Row> pending_;
    SortMetrics metrics_;
    std::size_t metrics_index_ = 0;
    std::size_t batch_largest_encoded_ = 0;
    std::size_t largest_encoded_ = 0;
    std::size_t path_length_ = 0;
    std::size_t run_limit_ = 4;
    std::size_t position_ = 0;
    bool batch_sorted_ = false;
    bool failed_ = false;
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

SortPlan::SortPlan(std::unique_ptr<Plan> child, SortKey key, Grouping grouping)
    : SortPlan(std::move(child), std::move(key)) {
    reducer_ = std::make_shared<const GroupReducer>(child_->schema(), key_, std::move(grouping));
}

const Schema& SortPlan::schema() const noexcept {
    return reducer_ ? reducer_->output_schema() : child_->schema();
}

std::unique_ptr<Iterator> SortPlan::make_iterator(ExecutionContext& context) const {
    auto child = child_->make_iterator(context);
    if (!child) {
        throw std::logic_error("Sort child plan returned a null iterator");
    }
    if (reducer_) {
        return std::make_unique<SortIterator>(std::move(child), reducer_, reducer_->intermediate_schema(),
                                              reducer_->intermediate_key(), context);
    }
    return std::make_unique<SortIterator>(std::move(child), nullptr, child_->schema(), key_, context);
}

}
