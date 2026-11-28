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
#include "rqe/storage/temp_run_file.hpp"
#include "rqe/storage/tier_run.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>

#include <vector>

namespace rqe {

namespace {

constexpr std::size_t minimum_buffer_bytes = 64;
// Spare buffers a merge reads ahead into, carved out of the memory planned for its inputs' buffers.
// An input waits for at most one block at a time, so a merge never takes more spares than it has inputs.
constexpr std::size_t read_ahead_spares = 4;
// Below this, smaller buffers would spend more on per-transfer latency than reading ahead saves.
constexpr std::size_t read_ahead_floor_bytes = 4096;

// Readers one merge may hold open, read when each sort opens, so sorts running side by side and their writers still fit.
std::size_t descriptor_fan_in_limit() {
    return open_run_file_limit();
}

// Separate descriptors keep the legacy run-list footprint and its memory boundaries intact.
struct TierSortRun {
    explicit TierSortRun(TierRun run) : file(std::move(run)), info(file.info()) {}
    TierRun file;
    RunFileInfo info;
    RunLink link = RunLink::None;
    std::uint8_t link_offset = unknown_key_offset;
};

template <class Run>
using RunList = std::vector<Run, BudgetAllocator<Run>>;

template <class Run>
using ReaderHandle = std::conditional_t<std::is_same_v<Run, TierSortRun>, std::shared_ptr<RunReader>, std::optional<RunReader>>;

void open_reader(std::optional<RunReader>& reader, const RunDescriptor& run, const Schema& schema,
                 ExecutionContext& context, std::size_t buffer_bytes, ReadAhead* read_ahead, std::size_t index) {
    if (read_ahead) {
        reader.emplace(run.file.path(), schema, context, *read_ahead, index);
    } else {
        reader.emplace(run.file.path(), schema, context, buffer_bytes);
    }
}

void open_reader(std::shared_ptr<RunReader>& reader, const TierSortRun& run, const Schema& schema,
                 ExecutionContext&, std::size_t buffer_bytes, ReadAhead*, std::size_t) {
    reader = run.file.open_reader(schema, buffer_bytes);
}

template <class Run, class Offset>
std::optional<Run> write_batch(ExecutionContext& context, const Schema& schema, std::span<const Row> rows,
                               std::size_t buffer, bool required, Offset offset) {
    if constexpr (std::is_same_v<Run, TierSortRun>) {
        auto& tiers = context.storage_tiers();
        const auto bytes = RunFileSize::for_rows(schema, rows);
        for (auto* tier : {&tiers.ssd(), &tiers.hdd()}) {
            if (auto writer = tier->try_write(schema, bytes, buffer)) {
                for (std::size_t i = 0; i < rows.size(); ++i) {
                    writer->append(rows[i], offset(i));
                }
                return TierSortRun{writer->finish()};
            }
        }
        if (required) {
            throw std::length_error("Sort run requires " + std::to_string(bytes) + " disk bytes; SSD available " +
                                    std::to_string(tiers.ssd().quota().available_bytes()) + ", HDD available " +
                                    std::to_string(tiers.hdd().quota().available_bytes()));
        }
        return std::nullopt;
    } else {
        auto file = TempRunFile::create(context.options().temporary_directory);
        auto charge = context.memory().reserve(path_charge_bytes(file.path().native().size()));
        RunWriter writer(file, schema, context, buffer);
        for (std::size_t i = 0; i < rows.size(); ++i) {
            writer.append(rows[i], offset(i));
        }
        return RunDescriptor{std::move(file), writer.finish(), std::move(charge)};
    }
}

template <class Run>
class RunReaderSource final : public MergeSource {
public:
    RunReaderSource(const Run& run, const Schema& schema, ExecutionContext& context,
                    std::size_t buffer_bytes, ReadAhead* read_ahead = nullptr, std::size_t index = 0)
        : read_ahead_(read_ahead) {
        open_reader(reader_, run, schema, context, buffer_bytes, read_ahead, index);
    }

    bool next(Row& output) override { return finished(reader_->next(output)); }
    bool next_coded(Row& output, std::size_t& offset) override { return finished(reader_->next(output, offset)); }

private:
    // Tells the merge's read-ahead once, when the run has been read to its end.
    bool finished(bool more) noexcept {
        if (!more && read_ahead_) {
            std::exchange(read_ahead_, nullptr)->finish_input();
        }
        return more;
    }

    ReadAhead* read_ahead_ = nullptr;
    ReaderHandle<Run> reader_;
};

// Strings this long exceed the small-string buffer of every standard library tested, so they hold a separate allocation.
constexpr std::size_t inline_string_limit = 32;

// A lower bound on the budgeted bytes destroying a row frees: its value array and its long strings' buffers.
std::size_t freed_bytes_lower_bound(const Row& row) {
    std::size_t bytes = row.column_count() * sizeof(Value);
    for (std::size_t i = 0; i < row.column_count(); i++) {
        const auto* text = std::get_if<ValueString>(&row.value(i).storage());
        if (text && text->size() > inline_string_limit) {
            bytes += text->size() + 1;
        }
    }
    return bytes;
}

// Sorted rows a sort still holds, followed by the runs that releasing memory moved their last rows into, newest first.
template <class Run>
class HeldRows {
public:
    HeldRows(BudgetedRows& rows, const Schema& schema, ExecutionContext& context)
        : rows_(rows), end_(rows.size()), schema_(schema), context_(context),
          tail_(BudgetAllocator<Run>{context.memory()}) {}

    bool next(Row& output) {
        std::size_t offset = 0;
        return next_coded(output, offset);
    }

    // Held rows keep no offsets, so only the first row's is known, and tail runs report what they stored.
    bool next_coded(Row& output, std::size_t& offset) {
        if (position_ < end_) {
            offset = position_ == 0 ? 0 : RowComparator::unknown_offset;
            output = std::move(rows_[position_++]);
            return true;
        }
        while (!tail_.empty()) {
            if (!reader_) {
                open_reader(reader_, tail_.back(), schema_, context_, buffer_bytes_, nullptr, 0);
            }
            if (reader_->next(output, offset)) {
                return true;
            }
            reader_.reset();
            tail_.pop_back();
        }
        return false;
    }

    [[nodiscard]] std::size_t memory_rows() const noexcept {
        return end_ - position_;
    }

    // The fewest rows from the end whose freed bytes, by the lower bound, reach target, or every row if none do, with their bound.
    [[nodiscard]] std::pair<std::size_t, std::size_t> rows_freeing(std::size_t target) const {
        std::size_t count = 0;
        std::size_t bytes = 0;
        while (count < memory_rows() && bytes < target) {
            bytes += freed_bytes_lower_bound(rows_[end_ - 1 - count]);
            count++;
        }
        return {count, bytes};
    }

    // The memory a new tail run keeps for as long as the sort holds it: its path charge and any growth of the run list.
    [[nodiscard]] std::size_t next_run_cost(std::size_t path_length) const noexcept {
        const std::size_t growth = tail_.size() < tail_.capacity() ? 0 : next_capacity() - tail_.capacity();
        const auto retained = std::is_same_v<Run, TierSortRun> ? StorageTier::retained_bytes(schema_, path_length)
                                                               : path_charge_bytes(path_length);
        return retained + growth * sizeof(Run);
    }

    // Writes the last count rows still in memory to a run read after the rest, then frees them.
    // The run list grows only after the run is complete, so a failure at any step leaves the rows and the memory as they were.
    std::optional<RunMetrics> spill_tail(std::size_t count, std::size_t buffer_bytes) {
        const auto first = end_ - count;
        auto run = write_batch<Run>(context_, schema_, std::span{rows_}.subspan(first, count), buffer_bytes, false,
                                    [first](std::size_t i) { return first + i == 0 ? 0 : RowComparator::unknown_offset; });
        if (!run) {
            return std::nullopt;
        }
        if (tail_.size() == tail_.capacity()) {
            tail_.reserve(next_capacity());
        }
        tail_.push_back(std::move(*run));
        for (std::size_t i = end_ - count; i < end_; i++) {
            rows_[i] = Row{};
        }
        end_ -= count;
        buffer_bytes_ = buffer_bytes;
        return RunMetrics{tail_.back().info.row_count, tail_.back().info.encoded_bytes};
    }

private:
    [[nodiscard]] std::size_t next_capacity() const noexcept {
        return std::max<std::size_t>(4, 2 * tail_.capacity());
    }

    BudgetedRows& rows_;
    std::size_t position_ = 0;
    std::size_t end_;
    const Schema& schema_;
    ExecutionContext& context_;
    RunList<Run> tail_;
    ReaderHandle<Run> reader_;
    std::size_t buffer_bytes_ = minimum_buffer_bytes;
};

// Feeds the held rows into the final merge after every run, since they hold each key's latest rows.
template <class Run>
class HeldRowsSource final : public MergeSource {
public:
    explicit HeldRowsSource(HeldRows<Run>& rows) : rows_(rows) {}

    bool next(Row& output) override { return rows_.next(output); }
    bool next_coded(Row& output, std::size_t& offset) override { return rows_.next_coded(output, offset); }

private:
    HeldRows<Run>& rows_;
};

// Runs already in key order, read one after another as a single merge input, with the rows still in memory before or after them.
// A chain is the runs from first on, read in reverse when its keys fall, so it allocates nothing beyond its one reader.
// Where one part ends and the next begins, the next part's first row takes the offset of the comparison that joined them.
template <class Run>
class ChainSource final : public MergeSource {
public:
    ChainSource(const RunList<Run>& runs, std::size_t first, std::size_t count, bool falling, HeldRows<Run>* front, HeldRows<Run>* back,
                std::size_t held_offset, const Schema& schema, ExecutionContext& context, std::size_t buffer_bytes,
                ReadAhead* read_ahead = nullptr, std::size_t index = 0)
        : runs_(runs), first_(first), count_(count), falling_(falling), front_(front), back_(back),
          held_offset_(held_offset), schema_(schema), context_(context), buffer_bytes_(buffer_bytes),
          read_ahead_(read_ahead), index_(index) {}

    bool next(Row& output) override {
        std::size_t offset = 0;
        return next_coded(output, offset);
    }

    bool next_coded(Row& output, std::size_t& offset) override {
        if (front_ && front_->next_coded(output, offset)) {
            started_ = true;
            return true;
        }
        if (front_) {
            front_ = nullptr;
            joint_offset_ = held_offset_;
        }
        while (position_ < count_) {
            if (!reader_) {
                const std::size_t index = run_index(position_);
                open_reader(reader_, runs_[index], schema_, context_, buffer_bytes_, read_ahead_, index_);
                if (position_ > 0) {
                    joint_offset_ = key_offset(runs_[std::max(index, run_index(position_ - 1))].link_offset);
                }
                at_joint_ = started_;
            }
            if (reader_->next(output, offset)) {
                take_joint(offset);
                return true;
            }
            reader_.reset();
            position_++;
        }
        // The chain's runs are all read, so its read-ahead learns that this input is done.
        if (read_ahead_) {
            std::exchange(read_ahead_, nullptr)->finish_input();
        }
        if (back_ && !back_started_) {
            back_started_ = true;
            joint_offset_ = held_offset_;
            at_joint_ = started_;
        }
        if (back_ && back_->next_coded(output, offset)) {
            take_joint(offset);
            return true;
        }
        return false;
    }

private:
    [[nodiscard]] std::size_t run_index(std::size_t position) const noexcept {
        return falling_ ? first_ + count_ - 1 - position : first_ + position;
    }

    // A part's first row is coded against the part before it rather than its own run's start.
    void take_joint(std::size_t& offset) {
        if (at_joint_) {
            offset = joint_offset_;
            at_joint_ = false;
        }
        started_ = true;
    }

    const RunList<Run>& runs_;
    std::size_t first_;
    std::size_t count_;
    bool falling_;
    HeldRows<Run>* front_;
    HeldRows<Run>* back_;
    std::size_t held_offset_;
    std::size_t joint_offset_ = RowComparator::unknown_offset;
    bool at_joint_ = false;
    bool started_ = false;
    bool back_started_ = false;
    const Schema& schema_;
    ExecutionContext& context_;
    std::size_t buffer_bytes_;
    ReadAhead* read_ahead_;
    std::size_t index_;
    std::size_t position_ = 0;
    ReaderHandle<Run> reader_;
};

// With a reducer, stored, spilled and merged rows are intermediate rows, finalized on output.
template <class Run>
class SortIterator final : public Iterator {
public:
    SortIterator(std::unique_ptr<Iterator> child, std::shared_ptr<const GroupReducer> reducer,
                 Schema schema, SortKey key, ExecutionContext& context)
        : child_(std::move(child)),
          reducer_(std::move(reducer)),
          schema_(std::move(schema)),
          key_(key),
          comparator_(schema_, std::move(key), context.stats()),
          context_(context),
          rows_(BudgetAllocator<Row>{context.memory()}),
          offsets_(BudgetAllocator<std::uint8_t>{context.memory()}),
          runs_(BudgetAllocator<Run>{context.memory()}) {}

    void open() override {
        if (is_open_) {
            throw std::logic_error("Sort iterator is already open");
        }

        metrics_ = {};
        descriptor_fan_in_ = descriptor_fan_in_limit();
        batch_largest_encoded_ = 0;
        largest_encoded_ = 0;
        batch_sorted_ = false;
        descending_arrival_ = false;
        track_chains_ = true;
        largest_key_bytes_ = 0;
        // Offsets fit in a byte, so keys of 255 or more columns sort without them.
        coding_ = context_.options().offset_value_coding && comparator_.key_arity() < unknown_key_offset;
        try {
            child_->open();
            opened_used_ = context_.memory().used_bytes();

            const std::size_t limit = context_.memory().limit_bytes();
            const bool large_budget = limit >= 1024 * 1024;
            // I/O buffers: a sixteenth of the budget, capped at one storage page.
            const std::size_t page_bytes = std::max(context_.options().page_bytes, minimum_buffer_bytes);
            const std::size_t io_buffer_bytes = std::clamp<std::size_t>(limit / 16, minimum_buffer_bytes, page_bytes);
            io_buffer_bytes_ = io_buffer_bytes;
            const std::size_t headroom_bytes = large_budget ? 16384 : std::max<std::size_t>(limit / 8, 1);
            // Estimated until the first run file exists, with room for its name and resolved symlinks.
            if constexpr (std::is_same_v<Run, TierSortRun>) {
                tier_paths_resolved_ = false;
                const auto& options = *context_.options().storage_tiers;
                // Resolved as the legacy estimate is, since a symlinked root such as /var on macOS lengthens every path.
                path_length_ = std::max(options.ssd.capacity_bytes ? resolved_directory_length(options.ssd.directory) : 0,
                                        resolved_directory_length(options.hdd.directory)) + 64;
            } else {
                path_length_ = resolved_directory_length(context_.options().temporary_directory) + 64;
            }
            // Reaching this many runs (descriptors worth an eighth of the budget) merges some early.
            run_limit_ = std::max<std::size_t>(4, limit / 8 / (sizeof(Run) + path_charge_bytes(path_length_)));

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
                largest_key_bytes_ = std::max(largest_key_bytes_, key_string_bytes(row));
                // Chaining keeps two key copies and makes two more per spill, which may take at most an eighth of the budget.
                // It pays off when runs hold many rows, so it also stops once sixteen of the widest rows no longer fit in memory.
                if (track_chains_ && (4 * key_copy_bytes(largest_key_bytes_) > limit / 8 ||
                                      16 * decoded_row_bound(batch_largest_encoded) > limit)) {
                    stop_tracking();
                }
                // A lone row only needs the smallest writer buffer, because a spill shrinks the buffer to fit.
                const std::size_t writer_bytes = (rows_.empty() ? minimum_buffer_bytes : io_buffer_bytes) +
                                                 new_run_bytes();
                // Run formation keeps room only for the child's next row, so a sort started while siblings hold memory still progresses.
                const std::size_t cushion = std::min(headroom_bytes, 2 * decoded_row_bound(batch_largest_encoded));
                const std::size_t required = scratch_bytes + capacity_growth + writer_bytes + cushion +
                                             staging_bytes(batch_largest_encoded) + 2 * allocation_slack_bytes;

                if (free_bytes() < required) {
                    // Rows held below this sort, such as a finished sort feeding a join, move to temporary storage before this sort spills its own.
                    const std::size_t deficit = required - free_bytes();
                    if (const std::size_t released = child_->release_memory(std::max(deficit, limit / 8)); released > 0) {
                        // The baseline drops too, so growth beyond it still measures this batch's bytes per row.
                        opened_used_ -= std::min(opened_used_, released);
                        continue;
                    }
                    if (rows_.empty()) {
                        // Chaining is optional, so its kept keys and reserved copies give way before the input is rejected.
                        if (track_chains_) {
                            stop_tracking();
                            continue;
                        }
                        throw std::bad_alloc();
                    }
                    // Collapsing tied keys in memory lets the batch keep growing, so a grouping whose result fits in memory never spills.
                    if (reducer_ && collapse_in_memory()) {
                        continue;
                    }
                    spill_rows(spill_granule(io_buffer_bytes, headroom_bytes), io_buffer_bytes, headroom_bytes);
                    continue;
                }

                release_offsets();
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
                release_offsets();
                metrics_.in_memory_rows = rows_.size();
                held_ = std::make_unique<HeldRows<Run>>(rows_, schema_, context_);
            } else {
                finish_run_formation(io_buffer_bytes, headroom_bytes);
                start_merge(io_buffer_bytes, headroom_bytes);
            }

            context_.stats().sort_metrics.push_back(metrics_);
            metrics_index_ = context_.stats().sort_metrics.size() - 1;
            is_open_ = true;
        } catch (...) {
            try {
                child_->close();
            } catch (...) {
            }
            merge_.reset();
            read_ahead_.reset();
            held_.reset();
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
        try {
            if (next_row(output)) {
                return true;
            }
            // Every reader has closed, so the read-ahead's bookkeeping goes as soon as the merge ends.
            settle_read_ahead();
            read_ahead_.reset();
            return false;
        } catch (...) {
            failed_ = true;
            throw;
        }
    }

    void close() override {
        settle_read_ahead();
        merge_.reset();
        read_ahead_.reset();
        held_.reset();
        pending_.reset();
        release_rows();
        release_runs();
        is_open_ = false;
        failed_ = false;
    }

    // Moves the last rows still held in memory to runs read after the rest, and returns the net bytes this freed.
    // Each run keeps a little memory while the sort holds it, so a run must free at least twice that, which can exceed a small request.
    std::size_t release_memory(std::size_t bytes) override {
        if (!is_open_ || failed_ || !held_) {
            return 0;
        }
        if (!bytes || !held_->memory_rows()) {
            return 0;
        }
        resolve_tier_paths();
        const std::size_t entry = context_.memory().remaining_bytes();
        const auto net = [&] {
            const std::size_t now = context_.memory().remaining_bytes();
            return now > entry ? now - entry : 0;
        };
        while (net() < bytes && held_->memory_rows() > 0) {
            const std::size_t cost = held_->next_run_cost(path_length_);
            const auto [count, lower_bound] = held_->rows_freeing(std::max(bytes - net(), 2 * cost));
            if (lower_bound < 2 * cost) {
                break;
            }
            const std::size_t before = context_.memory().remaining_bytes();
            const std::size_t needed = new_run_bytes() +
                                       staging_bytes(largest_encoded_) + allocation_slack_bytes;
            std::size_t buffer = io_buffer_bytes_;
            while (buffer > minimum_buffer_bytes && before < buffer + needed) {
                buffer /= 2;
            }
            try {
                auto& metrics = live_metrics();
                // Prepare the bounded statistics slot before a tail can be published and its rows freed.
                auto& detail = metrics.initial_runs;
                if (detail.size() == detail.capacity() && detail.size() < SortMetrics::listed_entries_limit) {
                    detail.reserve(std::min(SortMetrics::listed_entries_limit, 2 * detail.size() + 1));
                }
                const auto run = held_->spill_tail(count, buffer);
                if (!run) {
                    break;
                }
                metrics.record_initial_run(*run);
                metrics.in_memory_rows -= count;
            } catch (const std::bad_alloc&) {
                break;
            }
            // A run that kept more than it freed means the estimates are off, so stop rather than make things worse.
            if (context_.memory().remaining_bytes() <= before) {
                break;
            }
        }
        return net();
    }

private:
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
        Row row;
        if (!held_ || !held_->next(row)) {
            return false;
        }
        emit(output, std::move(row));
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
        std::size_t offset = 0;
        while (merge_->next(row, offset)) {
            if (!pending_) {
                pending_ = std::move(row);
                continue;
            }
            if (same_key(*pending_, row, offset)) {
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

    // Sorts the batch and collapses tied keys, unless it is still sorted with nothing admitted since.
    // When fallible, a batch whose sort scratch no longer fits stays as it was and false returns, since the sort allocates before it moves a row.
    bool sort_batch(bool fallible = false) {
        if (batch_sorted_) {
            return true;
        }
        // Before the first run, a newest row below the batch's first tells a grouping that input falls, so it spills from the top.
        if (reducer_ && runs_.empty() && rows_.size() > 1) {
            descending_arrival_ = comparator_.compare(rows_.back(), rows_.front()) < 0;
        }
        try {
            sort_rows(rows_.size());
        } catch (const std::bad_alloc&) {
            if (!fallible) {
                throw;
            }
            release_offsets();
            return false;
        }
        if (reducer_) {
            collapse_sorted_batch();
        }
        batch_sorted_ = true;
        return true;
    }

    // Rows the batch could sort in the memory free now, as each needs a scratch slot, with room for the allocation's header.
    [[nodiscard]] std::size_t sortable_rows() const noexcept {
        const std::size_t free = free_bytes();
        return free > allocation_slack_bytes ? (free - allocation_slack_bytes) / sizeof(Row) : 0;
    }

    // Absorbs each row into the earlier row it ties with, so Distinct keeps the first occurrence.
    // With offsets a row ties with its predecessor exactly when its offset is the key arity, so collapsing compares nothing.
    // A kept row's offset stays valid, since the rows before it were absorbed into one with the same key.
    void collapse_sorted_batch() {
        const bool coded = coding_ && offsets_.size() == rows_.size();
        std::size_t kept = 0;
        for (std::size_t i = 0; i < rows_.size(); i++) {
            const bool tied = kept > 0 && (coded ? offsets_[i] == comparator_.key_arity()
                                                 : comparator_.compare(rows_[kept - 1], rows_[i]) == 0);
            if (tied) {
                reducer_->combine(rows_[kept - 1], std::move(rows_[i]));
                metrics_.collapsed_rows++;
            } else {
                if (kept != i) {
                    rows_[kept] = std::move(rows_[i]);
                    if (coded) {
                        offsets_[kept] = offsets_[i];
                    }
                }
                kept++;
            }
        }
        rows_.erase(rows_.begin() + static_cast<std::ptrdiff_t>(kept), rows_.end());
        if (coded) {
            offsets_.resize(kept);
        }
        if (reducer_->mode() == Grouping::Mode::Aggregate) {
            // Combining can grow a row, for example when a NULL sum takes a value or MIN and MAX keep values from different rows.
            batch_largest_encoded_ = 0;
            for (const auto& row : rows_) {
                batch_largest_encoded_ = std::max(batch_largest_encoded_, RowCodec::encoded_size(row, schema_));
            }
            largest_encoded_ = std::max(largest_encoded_, batch_largest_encoded_);
        }
    }

    // Sorts the first count rows, keeping their offsets only when memory for them and the sort's scratch is free.
    // Offsets are an optimization, so admission reserves nothing for them, and spill and merge decisions read memory as if they were not held.
    void sort_rows(std::size_t count) {
        release_offsets();
        const std::size_t cache_rows = cache_run_rows();
        const std::size_t with_offsets = count * (sizeof(Row) + 2) + 4 * allocation_slack_bytes;
        if (coding_ && context_.memory().remaining_bytes() >= with_offsets) {
            const std::size_t before = context_.memory().used_bytes();
            metrics_.cache_runs += stable_merge_sort(rows_, count, comparator_, offsets_, cache_rows);
            offsets_bytes_ = context_.memory().used_bytes() - before;
        } else {
            metrics_.cache_runs += stable_merge_sort(rows_, count, comparator_, cache_rows);
        }
    }

    // Rows per cache-sized run, from the bytes each row of the batch holds, or 0 when cache runs are off.
    [[nodiscard]] std::size_t cache_run_rows() const noexcept {
        const std::size_t cache_bytes = context_.options().cache_bytes;
        if (cache_bytes == 0 || rows_.empty()) {
            return 0;
        }
        const std::size_t used = held_bytes();
        const std::size_t row_bytes = std::max<std::size_t>(1, (used > opened_used_ ? used - opened_used_ : 0) / rows_.size());
        return std::max<std::size_t>(2, cache_bytes / row_bytes);
    }

    // Keeps admitting only if collapsing freed a quarter of the batch, which bounds the repeated sorting.
    bool collapse_in_memory() {
        if (batch_sorted_) {
            return false;
        }
        const std::size_t before = rows_.size();
        if (!sort_batch(true)) {
            return false;
        }
        return rows_.size() <= before - before / 4;
    }

    // A spill frees at least twice what merging its run will cost, and later spills as many rows as all before, so runs soon reach batch size.
    [[nodiscard]] std::size_t spill_granule(std::size_t io_buffer_bytes, std::size_t headroom_bytes) const {
        const std::size_t used = held_bytes();
        const std::size_t row_bytes = std::max<std::size_t>(1, (used > opened_used_ ? used - opened_used_ : 0) / rows_.size());
        const std::size_t reader_rows = 2 * merge_cost(io_buffer_bytes, headroom_bytes, false).per_reader / row_bytes + 1;
        const std::uint64_t granule = std::max<std::uint64_t>(reader_rows, metrics_.initial_run_rows);
        return static_cast<std::size_t>(std::min<std::uint64_t>(granule, rows_.size()));
    }

    // Spills the first count rows, which hold their keys' earliest rows in the batch, so later runs and resident rows keep ties in input order.
    // With from_top it spills the largest sorted rows instead, which keeps a descending chain unbroken.
    void spill_rows(std::size_t count, std::size_t io_buffer_bytes, std::size_t headroom_bytes, bool from_top = false) {
        if (count == 0) {
            release_offsets();
            return;
        }
        resolve_tier_paths();
        if ((reducer_ || count == rows_.size() || from_top) && sort_batch(true)) {
            count = std::min(count, rows_.size());
            from_top = from_top || (reducer_ && count < rows_.size() && top_continues_chain(count));
        } else if (!batch_sorted_) {
            // An operator below can keep memory after rows are admitted, leaving too little to sort the whole batch, so the prefix that fits spills.
            if (reducer_ || count == rows_.size() || from_top) {
                count = std::clamp<std::size_t>(sortable_rows(), 1, rows_.size());
                from_top = false;
            }
            sort_rows(count);
        }
        // Equal keys stay on one side of the cut, so the rows left in memory stay strictly below the run, as a descending chain needs.
        std::size_t begin = from_top ? rows_.size() - count : 0;
        while (begin > 0 && from_top && same_key(rows_[begin - 1], rows_[begin], row_offset(begin))) {
            begin--;
            count++;
        }
        // Grow the run list before sizing the writer buffer from what remains, after chaining gives way if the growth would not fit.
        if (runs_.size() == runs_.capacity()) {
            const std::size_t capacity = std::max(std::min<std::size_t>(16, run_limit_ + 1), 2 * runs_.capacity());
            make_room(capacity * sizeof(Run) + allocation_slack_bytes);
            runs_.reserve(capacity);
        }

        // Chaining copies the run's first and last keys only if the writer still gets its smallest buffer, so admission reserves nothing for them.
        const std::size_t needed = staging_bytes(batch_largest_encoded_) + allocation_slack_bytes + new_run_bytes();
        make_room(2 * key_copy_bytes(largest_key_bytes_) + minimum_buffer_bytes + needed);
        // The run's first and last keys are copied before anything changes, so a failed copy leaves the sort as it was.
        std::size_t link_offset = RowComparator::unknown_offset;
        const RunLink link = track_chains_ ? link_to_newest(rows_[begin], rows_[begin + count - 1], link_offset) : RunLink::None;
        std::optional<Row> first;
        std::optional<Row> last;
        if (track_chains_) {
            first = key_row(rows_[begin]);
            last = key_row(rows_[begin + count - 1]);
        }

        // A large incoming row or the key copies may hold part of the writer's reserved buffer, so the buffer shrinks to fit.
        std::size_t buffer = io_buffer_bytes;
        while (buffer > minimum_buffer_bytes && free_bytes() < buffer + needed) {
            buffer /= 2;
        }
        // Offsets give way rather than take memory the writer needs, and the run is then written without them.
        if (context_.memory().remaining_bytes() < buffer + needed) {
            release_offsets();
        }

        auto run = write_batch<Run>(context_, schema_, std::span{rows_}.subspan(begin, count), buffer, true,
                                    [&](std::size_t i) { return coded(i == 0 ? 0 : row_offset(begin + i)); });
        if constexpr (std::is_same_v<Run, RunDescriptor>) {
            path_length_ = run->file.path().native().size();
        }
        runs_.push_back(std::move(*run));
        runs_.back().link = link;
        runs_.back().link_offset = key_offset_code(coded(link_offset));
        if (track_chains_) {
            chain_direction_ = link;
            newest_first_ = std::move(first);
            newest_last_ = std::move(last);
        }
        const auto& info = runs_.back().info;
        metrics_.record_initial_run({info.row_count, info.encoded_bytes});
        if (count == rows_.size()) {
            batch_largest_encoded_ = 0;
            batch_sorted_ = false;
            release_rows();
        } else {
            const auto first_spilled = rows_.begin() + static_cast<std::ptrdiff_t>(begin);
            rows_.erase(first_spilled, first_spilled + static_cast<std::ptrdiff_t>(count));
            // A sorted batch keeps its offsets for its next spill, with the new first row starting at 0, while a sorted prefix's go with it.
            if (batch_sorted_ && offsets_.size() == rows_.size() + count) {
                const auto first_offset = offsets_.begin() + static_cast<std::ptrdiff_t>(begin);
                offsets_.erase(first_offset, first_offset + static_cast<std::ptrdiff_t>(count));
                if (begin == 0) {
                    offsets_[0] = 0;
                }
            } else {
                release_offsets();
            }
        }
        if (runs_.size() >= run_limit_) {
            release_offsets();
            merge_early(run_limit_ / 2, io_buffer_bytes, headroom_bytes);
        }
    }

    // Rows still in memory join the final merge unwritten, so input just beyond memory writes only part of itself rather than everything.
    // As many of them spill as runs already hold, so a sort far beyond memory keeps none while its consumer and siblings run.
    void finish_run_formation(std::size_t io_buffer_bytes, std::size_t headroom_bytes) {
        sort_batch();
        // Rows that would sit before a descending chain spill from the top, so the run and what stays in memory both continue it.
        const bool from_top = resident_place() == ResidentPlace::Before;
        const std::size_t before = free_bytes();
        const auto first = static_cast<std::size_t>(std::min<std::uint64_t>(rows_.size(), metrics_.initial_run_rows));
        spill_rows(first, io_buffer_bytes, headroom_bytes, from_top);
        // More runs than one merge may open need intermediate merges, which run without resident rows, so the rest spills as well.
        // The resident rows themselves open no file, so they do not count against the limit.
        if (!rows_.empty() && merge_inputs() > descriptor_fan_in_) {
            spill_rows(rows_.size(), io_buffer_bytes, headroom_bytes, from_top);
        }
        if (!rows_.empty() && !final_merge_fits(io_buffer_bytes, headroom_bytes)) {
            // One more sorted prefix, sized by what each spilled row freed, makes room to merge every run with the rest.
            const std::size_t after = free_bytes();
            const std::size_t freed_per_row = after > before ? (after - before) / first : 0;
            const std::size_t buffer = final_merge_buffer(io_buffer_bytes, headroom_bytes);
            const std::size_t needed = final_merge_bytes(merge_inputs() + 1, buffer, headroom_bytes) + new_run_bytes();
            const std::size_t count = freed_per_row == 0 ? rows_.size() :
                                      (needed > after ? needed - after : 0) / freed_per_row + 1;
            spill_rows(std::min(count, rows_.size()), io_buffer_bytes, headroom_bytes, from_top);
            if (!rows_.empty() && !final_merge_fits(io_buffer_bytes, headroom_bytes)) {
                spill_rows(rows_.size(), io_buffer_bytes, headroom_bytes, from_top);
            }
        }
        metrics_.in_memory_rows = rows_.size();
    }

    // The free memory a final merge of runs inputs needs, the inverse of permitted_fan_in, where readers get half the spare memory unless the merge is two-way.
    [[nodiscard]] std::size_t final_merge_bytes(std::size_t runs, std::size_t buffer_bytes,
                                                std::size_t headroom_bytes) const {
        const auto cost = merge_cost(buffer_bytes, headroom_bytes, false);
        const std::size_t readers = runs <= 2 ? runs : 2 * runs;
        return cost.fixed + readers * cost.per_reader + 1;
    }

    [[nodiscard]] bool final_merge_fits(std::size_t io_buffer_bytes, std::size_t headroom_bytes) const {
        return permitted_fan_in(final_merge_buffer(io_buffer_bytes, headroom_bytes), headroom_bytes, false) >=
               merge_inputs();
    }

    void resolve_tier_paths() {
        if constexpr (std::is_same_v<Run, TierSortRun>) {
            if (!tier_paths_resolved_) {
                auto& tiers = context_.storage_tiers();
                const auto ssd_length = context_.options().storage_tiers->ssd.capacity_bytes ? tiers.ssd().root().native().size() : 0;
                path_length_ = std::max(ssd_length, tiers.hdd().root().native().size()) + 64;
                const auto retained = sizeof(Run) + StorageTier::retained_bytes(schema_, path_length_);
                run_limit_ = std::max<std::size_t>(4, context_.memory().limit_bytes() / 8 / retained);
                tier_paths_resolved_ = true;
            }
        }
    }

    [[nodiscard]] std::size_t new_run_bytes() const noexcept {
        if constexpr (std::is_same_v<Run, TierSortRun>) {
            return StorageTier::writer_bytes(schema_, path_length_);
        }
        return RunWriter::metadata_bytes(schema_, path_length_) + path_charge_bytes(path_length_);
    }

    // Merges runs during run formation to bound the charged descriptors.
    // Each merge takes the window that rewrites the fewest bytes per run it removes, so similar small runs merge before a large one is rewritten.
    // It is best-effort, since siblings may hold the memory a merge needs.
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
            const auto [begin, width] = choose_early_window(fan_in);
            merge_window(begin, width, buffer);
        }
    }

    // The contiguous window of two to fan_in runs with the fewest bytes per run removed.
    // A window that always had to reach a fixed width would take in the last merged run again and again, rewriting it every time.
    [[nodiscard]] std::pair<std::size_t, std::size_t> choose_early_window(std::size_t fan_in) const {
        std::size_t best_begin = 0;
        std::size_t best_width = 2;
        std::uint64_t best_bytes = runs_[0].info.file_bytes + runs_[1].info.file_bytes;
        for (std::size_t width = 2; width <= std::min(fan_in, runs_.size()); width++) {
            std::uint64_t total = 0;
            for (std::size_t i = 0; i < width; i++) {
                total += runs_[i].info.file_bytes;
            }
            for (std::size_t begin = 0; begin + width <= runs_.size(); begin++) {
                if (begin > 0) {
                    total += runs_[begin + width - 1].info.file_bytes;
                    total -= runs_[begin - 1].info.file_bytes;
                }
                if (smaller_ratio(total, width - 1, best_bytes, best_width - 1)) {
                    best_begin = begin;
                    best_width = width;
                    best_bytes = total;
                }
            }
        }
        return {best_begin, best_width};
    }

    // Whether a / b < c / d, exactly for any 64-bit totals, since the divisors are fan-ins whose products stay small.
    [[nodiscard]] static bool smaller_ratio(std::uint64_t a, std::uint64_t b, std::uint64_t c, std::uint64_t d) noexcept {
        if (a / b != c / d) {
            return a / b < c / d;
        }
        return (a % b) * d < (c % d) * b;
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

    struct MergeCost {
        std::size_t fixed;
        std::size_t per_reader;
    };

    // Each reader costs its buffer, file bookkeeping, current row and tree slot.
    // Rows are bounded by the largest seen, not the average, so a planned merge cannot run out of memory midway.
    [[nodiscard]] MergeCost merge_cost(std::size_t buffer_bytes, std::size_t headroom_bytes, bool with_writer) const {
        const std::size_t row_bound = decoded_row_bound(largest_encoded_);
        const std::size_t per_reader = buffer_bytes + allocation_slack_bytes + row_bound +
                                       LoserTree::bookkeeping_bytes(1) +
                                       RunReader::metadata_bytes(schema_, path_length_) +
                                       (std::is_same_v<Run, TierSortRun> ? StorageTier::reader_pin_bytes() : 0);
        const std::size_t grouping_rows = reducer_ ? (with_writer ? 1 : 3) : 0;
        const std::size_t resident_slot = !with_writer && !rows_.empty() ? LoserTree::bookkeeping_bytes(1) : 0;
        // Intermediate merges run inside open(), when nothing above the sort allocates, so they need only a small cushion.
        const std::size_t cushion = with_writer ? 4 * allocation_slack_bytes : headroom_bytes;
        const std::size_t fixed = cushion + row_bound + staging_bytes(largest_encoded_) +
                                  (with_writer ? buffer_bytes + allocation_slack_bytes + new_run_bytes() : 0) +
                                  grouping_rows * row_bound + resident_slot;
        return {fixed, per_reader};
    }

    // Readers the remaining budget allows.
    [[nodiscard]] std::size_t permitted_fan_in(std::size_t buffer_bytes,
                                               std::size_t headroom_bytes,
                                               bool with_writer) const {
        const auto cost = merge_cost(buffer_bytes, headroom_bytes, with_writer);
        const std::size_t remaining = free_bytes();
        if (remaining <= cost.fixed) {
            return 0;
        }
        const std::size_t fan_in = (remaining - cost.fixed) / cost.per_reader;
        // The final merge stays allocated while the consumer streams, so it takes half the spare memory, but never less than a two-way merge.
        const std::size_t by_memory = with_writer ? fan_in : std::max(std::min<std::size_t>(fan_in, 2), fan_in / 2);
        return std::min(by_memory, descriptor_fan_in_);
    }

    // Picks the next contiguous window (tie order across runs is their position), sized so later merges use the full fan-in.
    // Among windows of that width it takes the one with the fewest bytes.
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
        if constexpr (std::is_same_v<Run, TierSortRun>) {
            merge_tier_window(begin, width, io_buffer_bytes);
        } else {
            const bool one_chain = chain_window(begin, width);
            auto file = TempRunFile::create(context_.options().temporary_directory);
            auto charge = context_.memory().reserve(path_charge_bytes(file.path().native().size()));
            RunWriter writer(file, schema_, context_, io_buffer_bytes);
            merge_rows(writer, begin, width, io_buffer_bytes, one_chain);
            install_merged(RunDescriptor{std::move(file), writer.finish(), std::move(charge)}, begin, width, one_chain);
        }
    }

    // A window inside one chain merges into a run with the same ends, so the chain survives.
    // Otherwise the merged run's ends are unknown, and the chains around it are cut.
    [[nodiscard]] bool chain_window(std::size_t begin, std::size_t width) const {
        return width > 1 && std::all_of(runs_.begin() + static_cast<std::ptrdiff_t>(begin + 1),
                                        runs_.begin() + static_cast<std::ptrdiff_t>(begin + width),
                                        [](const Run& run) { return run.link != RunLink::None; });
    }

    // The output of merging a window, which is exact for plain merging and an upper bound when groups combine.
    [[nodiscard]] std::uint64_t window_bytes(std::size_t begin, std::size_t width) const {
        RunFileSize size{schema_};
        for (std::size_t i = begin; i < begin + width; i++) {
            size.add_run(runs_[i].info);
        }
        return size.bytes();
    }

    // The output is reserved while every input stays charged, on SSD if it fits and otherwise on HDD.
    // A narrower window was measured not to help when neither fits, since the last merges hold most of the data, so the sort stops.
    // The output is published before its inputs go, and each input is removed before the list shifts, so no move deletes a file.
    void merge_tier_window(std::size_t begin, std::size_t width, std::size_t io_buffer_bytes) {
        auto& tiers = context_.storage_tiers();
        const auto bytes = window_bytes(begin, width);
        for (auto* tier : {&tiers.ssd(), &tiers.hdd()}) {
            if (auto writer = tier->try_write(schema_, bytes, io_buffer_bytes)) {
                const bool one_chain = chain_window(begin, width);
                merge_rows(*writer, begin, width, io_buffer_bytes, one_chain);
                TierSortRun merged{writer->finish()};
                for (std::size_t i = begin; i < begin + width; i++) {
                    runs_[i].file.remove();
                }
                install_merged(std::move(merged), begin, width, one_chain);
                return;
            }
        }
        throw std::length_error("Sort intermediate merge requires " + std::to_string(bytes) +
                                " disk bytes beside its inputs; SSD available " +
                                std::to_string(tiers.ssd().quota().available_bytes()) + ", HDD available " +
                                std::to_string(tiers.hdd().quota().available_bytes()));
    }

    template <class Writer>
    void merge_rows(Writer& writer, std::size_t begin, std::size_t width, std::size_t io_buffer_bytes, bool one_chain) {
        {
            std::size_t buffer = io_buffer_bytes;
            const auto read_ahead = plan_read_ahead(one_chain ? 1 : width, buffer);
            // The runs of one chain are already in order with each other, so they are copied back to back without comparisons.
            std::vector<std::unique_ptr<MergeSource>> sources;
            if (one_chain) {
                const bool falling = runs_[begin + 1].link == RunLink::Before;
                sources.push_back(std::make_unique<ChainSource<Run>>(runs_, begin, width, falling, nullptr, nullptr,
                                                                RowComparator::unknown_offset, schema_, context_,
                                                                buffer, read_ahead.get(), 0));
            } else {
                sources.reserve(width);
                for (std::size_t i = begin; i < begin + width; i++) {
                    sources.push_back(std::make_unique<RunReaderSource<Run>>(
                        runs_[i], schema_, context_, buffer, read_ahead.get(), i - begin));
                }
            }
            // The merge's offsets follow its rows into the new run, which starts at 0, and a group keeps its first row's offset.
            LoserTree tree{std::move(sources), comparator_, context_.memory(), coding_};
            if (read_ahead) {
                read_ahead->start();
            }
            Row row;
            std::size_t offset = 0;
            std::optional<Row> pending;
            std::size_t pending_offset = 0;
            bool first = true;
            while (tree.next(row, offset)) {
                if (!reducer_) {
                    writer.append(row, coded(first ? 0 : offset));
                    first = false;
                    continue;
                }
                if (pending && same_key(*pending, row, offset)) {
                    reducer_->combine(*pending, std::move(row));
                    metrics_.collapsed_rows++;
                    continue;
                }
                if (pending) {
                    append_merged(writer, *pending, pending_offset);
                }
                pending = std::move(row);
                pending_offset = coded(first ? 0 : offset);
                first = false;
            }
            if (pending) {
                append_merged(writer, *pending, pending_offset);
            }
            if (read_ahead) {
                record_read_ahead(metrics_, *read_ahead);
            }
        }
    }

    // Replaces the window's runs with the merged one, after the merge has finished and published it.
    void install_merged(Run merged, std::size_t begin, std::size_t width, bool one_chain) {
        metrics_.record_intermediate_merge({width, {merged.info.row_count, merged.info.encoded_bytes}});
        // One chain's merged run starts and ends with the window's own end rows, so its joint offset carries over.
        merged.link = one_chain ? runs_[begin].link : RunLink::None;
        merged.link_offset = one_chain ? runs_[begin].link_offset : unknown_key_offset;
        if (!one_chain) {
            if (begin + width < runs_.size()) {
                runs_[begin + width].link = RunLink::None;
            } else {
                forget_newest();
            }
        }

        const auto first = runs_.begin() + static_cast<std::ptrdiff_t>(begin);
        runs_.erase(first, first + static_cast<std::ptrdiff_t>(width));
        runs_.insert(runs_.begin() + static_cast<std::ptrdiff_t>(begin), std::move(merged));
    }

    // A combined group can outgrow every input row, so later merge planning must see its size.
    template <class Writer>
    void append_merged(Writer& writer, const Row& row, std::size_t offset) {
        if (reducer_->mode() == Grouping::Mode::Aggregate) {
            largest_encoded_ = std::max(largest_encoded_, RowCodec::encoded_size(row, schema_));
        }
        writer.append(row, offset);
    }

    // Buffers shrink toward a 16 KiB floor, near the SSD latency-bandwidth product, while that saves merge passes.
    [[nodiscard]] std::size_t final_merge_buffer(std::size_t io_buffer_bytes, std::size_t headroom_bytes) const {
        std::size_t buffer = io_buffer_bytes;
        const std::size_t page_floor = std::min<std::size_t>(io_buffer_bytes, 16 * 1024);
        const std::size_t wanted = std::min(merge_inputs(), descriptor_fan_in_);
        while (buffer / 2 >= page_floor && permitted_fan_in(buffer, headroom_bytes, false) < wanted) {
            buffer /= 2;
        }
        return buffer;
    }

    // Resident rows remain only when every run merges with them in one step, so intermediate merges arise only without them.
    void start_merge(std::size_t io_buffer_bytes, std::size_t headroom_bytes) {
        // The kept keys only place the resident rows, so they are freed before the merge plans its memory, as are the offsets.
        std::size_t held_offset = RowComparator::unknown_offset;
        ResidentPlace place = rows_.empty() ? ResidentPlace::Apart : resident_place(held_offset);
        forget_newest();
        release_offsets();
        std::size_t buffer = final_merge_buffer(io_buffer_bytes, headroom_bytes);
        // Below the floor buffers shrink only as far as a two-way merge needs, or a single input, such as one chain, reads alone.
        const std::size_t least_fan_in = std::min<std::size_t>(2, merge_inputs());
        while (rows_.empty() && buffer > minimum_buffer_bytes && permitted_fan_in(buffer, headroom_bytes, false) < least_fan_in) {
            buffer /= 2;
        }
        std::size_t final_fan_in = permitted_fan_in(buffer, headroom_bytes, false);
        // Each input's estimate bounds its worst case.
        // So a merge the estimates rule out is still tried, and the budget rejects it only if it really does not fit.
        if (rows_.empty() && final_fan_in < least_fan_in) {
            final_fan_in = least_fan_in;
        }

        if (merge_inputs() > final_fan_in) {
            forget_chains();
            place = ResidentPlace::Apart;
            while (buffer > minimum_buffer_bytes && permitted_fan_in(buffer, headroom_bytes, true) < 2) {
                buffer /= 2;
            }
            // Fan-ins are recomputed after every merge, because combined groups can raise the largest row size.
            while (true) {
                // As above, widths the estimates rule out are tried at the least that still makes progress.
                const std::size_t intermediate_fan_in = std::max<std::size_t>(permitted_fan_in(buffer, headroom_bytes, true), 2);
                final_fan_in = std::max<std::size_t>(permitted_fan_in(buffer, headroom_bytes, false), 1);
                if (runs_.size() <= final_fan_in) {
                    break;
                }
                const auto [begin, width] = choose_window(intermediate_fan_in, final_fan_in);
                merge_window(begin, width, buffer);
            }
        }

        read_ahead_ = plan_read_ahead(file_inputs(), buffer);
        metrics_.merge_buffer_bytes = buffer;
        if (!rows_.empty()) {
            held_ = std::make_unique<HeldRows<Run>>(rows_, schema_, context_);
        }
        HeldRows<Run>* resident = place == ResidentPlace::Apart ? nullptr : held_.get();
        const bool resident_first = place == ResidentPlace::Before;
        // Chains go in order of their first run, which is also the order of their tied rows.
        std::vector<std::unique_ptr<MergeSource>> sources;
        sources.reserve(merge_inputs() + 1);
        for (std::size_t begin = 0; begin < runs_.size();) {
            std::size_t end = begin + 1;
            while (end < runs_.size() && runs_[end].link != RunLink::None) {
                end++;
            }
            const bool newest = end == runs_.size();
            const std::size_t index = sources.size();
            if (end - begin == 1 && !(newest && resident)) {
                sources.push_back(std::make_unique<RunReaderSource<Run>>(runs_[begin], schema_, context_, buffer,
                                                                    read_ahead_.get(), index));
            } else {
                const bool falling = end - begin > 1 && runs_[begin + 1].link == RunLink::Before;
                HeldRows<Run>* front = newest && resident && resident_first ? resident : nullptr;
                HeldRows<Run>* back = newest && resident && !resident_first ? resident : nullptr;
                sources.push_back(std::make_unique<ChainSource<Run>>(runs_, begin, end - begin, falling, front, back,
                                                                coded(held_offset), schema_,
                                                                context_, buffer, read_ahead_.get(), index));
            }
            metrics_.chained_runs += end - begin - 1;
            begin = end;
        }
        if (held_ && !resident) {
            sources.push_back(std::make_unique<HeldRowsSource<Run>>(*held_));
        }
        metrics_.final_fan_in = sources.size();
        merge_ = std::make_unique<LoserTree>(std::move(sources), comparator_, context_.memory(), coding_);
        if (read_ahead_) {
            read_ahead_->start();
        }
    }

    // The final merge's inputs that read run files, one per chain of runs.
    [[nodiscard]] std::size_t file_inputs() const noexcept {
        std::size_t inputs = 0;
        for (std::size_t i = 0; i < runs_.size(); i++) {
            inputs += runs_[i].link == RunLink::None || i == 0 ? 1 : 0;
        }
        return inputs;
    }

    // Splits the memory planned for inputs buffers of buffer_bytes into that many buffers plus spares, so the merge reads ahead in the same memory.
    // It then lowers buffer_bytes to the smaller size, unless reading ahead is off or the smaller buffers would fall below the floor.
    [[nodiscard]] std::unique_ptr<ReadAhead> plan_read_ahead(std::size_t inputs, std::size_t& buffer_bytes) {
        const std::size_t spares = std::min(inputs, read_ahead_spares);
        if (std::is_same_v<Run, TierSortRun> || !context_.options().read_ahead || inputs == 0 ||
            ReadAhead::split_buffer_bytes(inputs, buffer_bytes, spares) < read_ahead_floor_bytes) {
            return nullptr;
        }
        try {
            auto read_ahead = std::make_unique<ReadAhead>(schema_, key_, context_, inputs, buffer_bytes, spares);
            buffer_bytes = read_ahead->buffer_bytes();
            return read_ahead;
        } catch (const std::bad_alloc&) {
            return nullptr;
        }
    }

    // Adds a finished merge's read-ahead counts to metrics.
    static void record_read_ahead(SortMetrics& metrics, const ReadAhead& read_ahead) {
        const auto& counts = read_ahead.metrics();
        metrics.read_ahead_buffers = std::max(metrics.read_ahead_buffers, read_ahead.spare_buffers());
        metrics.demand_blocks += counts.demand_blocks;
        metrics.prefetched_blocks += counts.prefetched_blocks;
        metrics.prefetch_waits += counts.prefetch_waits;
        metrics.prefetch_wait_seconds += counts.prefetch_wait_seconds;
        metrics.forecast_comparisons += counts.forecast_comparisons;
    }

    // The registered metrics take the final merge's read-ahead counts on top of the earlier merges', so this may run more than once.
    void settle_read_ahead() {
        if (!read_ahead_ || !is_open_) {
            return;
        }
        auto& live = live_metrics();
        live.read_ahead_buffers = metrics_.read_ahead_buffers;
        live.demand_blocks = metrics_.demand_blocks;
        live.prefetched_blocks = metrics_.prefetched_blocks;
        live.prefetch_waits = metrics_.prefetch_waits;
        live.prefetch_wait_seconds = metrics_.prefetch_wait_seconds;
        live.forecast_comparisons = metrics_.forecast_comparisons;
        record_read_ahead(live, *read_ahead_);
    }

    void release_rows() noexcept {
        BudgetedRows empty{rows_.get_allocator()};
        rows_.swap(empty);
        release_offsets();
    }

    void release_offsets() noexcept {
        KeyOffsets empty{offsets_.get_allocator()};
        offsets_.swap(empty);
        offsets_bytes_ = 0;
    }

    // Free and held memory as a sort without offsets would see them, so offsets never change when the sort spills or merges.
    [[nodiscard]] std::size_t free_bytes() const noexcept {
        return context_.memory().remaining_bytes() + offsets_bytes_;
    }

    [[nodiscard]] std::size_t held_bytes() const noexcept {
        return context_.memory().used_bytes() - offsets_bytes_;
    }

    // Offsets travel only while coding, so a sort without it writes and compares exactly as before.
    [[nodiscard]] std::size_t coded(std::size_t offset) const noexcept {
        return coding_ ? offset : RowComparator::unknown_offset;
    }

    // A batch row's offset against the row before it, when the batch's offsets are known.
    [[nodiscard]] std::size_t row_offset(std::size_t index) const {
        return coding_ && index < offsets_.size() ? key_offset(offsets_[index]) : RowComparator::unknown_offset;
    }

    // Whether a row ties with the row before it in sorted order, read from its offset when known.
    [[nodiscard]] bool same_key(const Row& earlier, const Row& later, std::size_t later_offset) const {
        if (later_offset <= comparator_.key_arity()) {
            return later_offset == comparator_.key_arity();
        }
        return comparator_.compare(earlier, later) == 0;
    }

    // Swapping rather than clear() returns the list's capacity to the budget.
    void release_runs() noexcept {
        RunList<Run> empty{runs_.get_allocator()};
        runs_.swap(empty);
        forget_newest();
    }

    // A copy of the row's key columns alone, NULL elsewhere, since key comparisons read nothing else and wide rows would cost memory.
    [[nodiscard]] Row key_row(const Row& row) const {
        RowStorage values{BudgetAllocator<Value>{context_.memory()}};
        values.reserve(row.column_count());
        for (std::size_t i = 0; i < row.column_count(); i++) {
            values.push_back(Value::null(schema_.column(i).type));
        }
        for (const auto& column : key_) {
            values[column.index] = row.value(column.index).clone(context_.memory());
        }
        return Row::from_storage(std::move(values));
    }

    // The string bytes in a row's key columns, which a key copy clones.
    [[nodiscard]] std::size_t key_string_bytes(const Row& row) const {
        std::size_t bytes = 0;
        for (const auto& column : key_) {
            if (const auto* text = std::get_if<ValueString>(&row.value(column.index).storage())) {
                bytes += text->size();
            }
        }
        return bytes;
    }

    // Upper bound on one key copy's charge: its value array, then one allocation per key column, whose strings hold key_bytes in all.
    [[nodiscard]] std::size_t key_copy_bytes(std::size_t key_bytes) const noexcept {
        return allocation_slack_bytes + schema_.column_count() * sizeof(Value) + key_.size() * allocation_slack_bytes +
               key_bytes;
    }

    // Ends chaining for the rest of this sort, freeing the kept keys, so later runs are merged as they would be without it.
    void stop_tracking() noexcept {
        track_chains_ = false;
        forget_newest();
    }

    // Chaining gives way when an allocation the sort cannot do without would otherwise not fit.
    // Offsets give way after that, so the allocation sees the memory it would without them.
    void make_room(std::size_t bytes) noexcept {
        if (track_chains_ && free_bytes() < bytes) {
            stop_tracking();
        }
        if (context_.memory().remaining_bytes() < bytes) {
            release_offsets();
        }
    }

    void forget_newest() noexcept {
        newest_first_.reset();
        newest_last_.reset();
        chain_direction_ = RunLink::None;
    }

    // How a new run with these first and last rows continues the newest run's chain, keeping one direction per chain.
    // Equal keys may continue upward, because the newer run's rows come after the older run's, but never downward.
    // A grouping's sorted batch spills its largest rows when they continue a descending chain that its smallest rows would not continue upward.
    [[nodiscard]] bool top_continues_chain(std::size_t count) const {
        if (!track_chains_) {
            return false;
        }
        if (!newest_first_) {
            return descending_arrival_;
        }
        std::size_t offset = 0;
        return link_to_newest(rows_[rows_.size() - count], rows_.back(), offset) == RunLink::Before &&
               link_to_newest(rows_.front(), rows_[count - 1], offset) != RunLink::After;
    }

    // Also sets offset to where the new run meets the newest in the chain's reading order.
    [[nodiscard]] RunLink link_to_newest(const Row& first, const Row& last, std::size_t& offset) const {
        if (!newest_first_) {
            return RunLink::None;
        }
        if (chain_direction_ != RunLink::Before && comparator_.compare_from(*newest_last_, first, 0, offset) <= 0) {
            return RunLink::After;
        }
        if (chain_direction_ != RunLink::After && comparator_.compare_from(last, *newest_first_, 0, offset) < 0) {
            return RunLink::Before;
        }
        return RunLink::None;
    }

    enum class ResidentPlace {
        Apart,
        After,
        Before
    };

    // Where the sorted rows still in memory, which are the newest, can join the newest chain: after it going up, or strictly before it going down.
    // Also sets offset to where the rows in memory meet the chain in its reading order.
    [[nodiscard]] ResidentPlace resident_place(std::size_t& offset) const {
        if (rows_.empty() || !newest_first_) {
            return ResidentPlace::Apart;
        }
        if (chain_direction_ != RunLink::Before && comparator_.compare_from(*newest_last_, rows_.front(), 0, offset) <= 0) {
            return ResidentPlace::After;
        }
        if (chain_direction_ != RunLink::After && comparator_.compare_from(rows_.back(), *newest_first_, 0, offset) < 0) {
            return ResidentPlace::Before;
        }
        return ResidentPlace::Apart;
    }

    [[nodiscard]] ResidentPlace resident_place() const {
        std::size_t offset = 0;
        return resident_place(offset);
    }

    // Inputs the final merge needs for the runs alone, counting each chain as one.
    [[nodiscard]] std::size_t merge_inputs() const noexcept {
        return static_cast<std::size_t>(std::count_if(runs_.begin(), runs_.end(), [](const Run& run) {
            return run.link == RunLink::None;
        }));
    }

    // Too many chains for one merge pass means intermediate merges, which combine runs by position, so every run becomes its own input.
    void forget_chains() noexcept {
        for (auto& run : runs_) {
            run.link = RunLink::None;
        }
        forget_newest();
    }

    std::unique_ptr<Iterator> child_;
    std::shared_ptr<const GroupReducer> reducer_;
    Schema schema_;
    SortKey key_;
    RowComparator comparator_;
    ExecutionContext& context_;
    BudgetedRows rows_;
    // The batch's key offsets while it is sorted, or a sorted prefix's while it spills, and what they charge.
    KeyOffsets offsets_;
    std::size_t offsets_bytes_ = 0;
    RunList<Run> runs_;
    std::unique_ptr<HeldRows<Run>> held_;
    // The final merge's read-ahead, which outlives the readers inside the merge.
    std::unique_ptr<ReadAhead> read_ahead_;
    std::unique_ptr<LoserTree> merge_;
    // Group the final merge is combining, in intermediate form.
    std::optional<Row> pending_;
    SortMetrics metrics_;
    std::size_t metrics_index_ = 0;
    std::size_t batch_largest_encoded_ = 0;
    std::size_t largest_encoded_ = 0;
    std::size_t path_length_ = 0;
    bool tier_paths_resolved_ = false;
    // The newest run's first and last rows and its chain's direction, so the next run can tell whether it continues the chain.
    std::optional<Row> newest_first_;
    std::optional<Row> newest_last_;
    RunLink chain_direction_ = RunLink::None;
    // Readers one merge may open, read from the process limit when the sort opens.
    std::size_t descriptor_fan_in_ = 2;
    // Budget in use once the child opened, so growth beyond it estimates the batch's bytes per row.
    std::size_t opened_used_ = 0;
    std::size_t run_limit_ = 4;
    std::size_t io_buffer_bytes_ = minimum_buffer_bytes;
    bool batch_sorted_ = false;
    // Whether a grouping's input fell within its first batch, which decides the end of the sorted batch its first run takes.
    bool descending_arrival_ = false;
    // Whether runs are still compared for chaining, which stops for keys too wide to copy cheaply or when memory runs short.
    bool track_chains_ = true;
    // Whether this sort carries offset-value codes.
    bool coding_ = false;
    // The most string bytes any input row's key held, which bounds every key copy.
    std::size_t largest_key_bytes_ = 0;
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
    const Schema& schema = reducer_ ? reducer_->intermediate_schema() : child_->schema();
    const SortKey& key = reducer_ ? reducer_->intermediate_key() : key_;
    if (context.options().storage_tiers) {
        return std::make_unique<SortIterator<TierSortRun>>(std::move(child), reducer_, schema, key, context);
    }
    return std::make_unique<SortIterator<RunDescriptor>>(std::move(child), reducer_, schema, key, context);
}

}
