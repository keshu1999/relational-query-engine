#include "rqe/operator/hash_join.hpp"
#include "rqe/execution/budget_allocator.hpp"
#include "rqe/execution/execution_context.hpp"
#include "rqe/execution/interrupt.hpp"
#include "rqe/sort/key_comparator.hpp"
#include "rqe/sort/merge_sort.hpp"
#include "rqe/sort/row_comparator.hpp"
#include "rqe/storage/run_file.hpp"
#include "rqe/storage/temp_run_file.hpp"
#include "rqe/data/hash.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <filesystem>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

namespace rqe {

namespace {

constexpr std::size_t minimum_buffer_bytes = 64;
// More partitions per pass would leave each writer's buffer too small to write efficiently.
constexpr std::size_t maximum_partitions = 64;
// Reaching this depth means keys kept sharing a partition under that many independent hashes, which distinct keys essentially never do.
constexpr std::size_t maximum_depth = 64;
// Strings this long hold a separate allocation in every standard library tested.
constexpr std::size_t inline_string_limit = 32;
constexpr std::size_t no_row = std::numeric_limits<std::size_t>::max();
constexpr int left_side = 0;
constexpr int right_side = 1;

using Hashes = std::vector<std::uint64_t, BudgetAllocator<std::uint64_t>>;
using Links = std::vector<std::size_t, BudgetAllocator<std::size_t>>;
using Flags = std::vector<std::uint8_t, BudgetAllocator<std::uint8_t>>;
// A build row's flag after a match, and the flag on a key's first row once one walk has flagged all of that key's rows.
constexpr std::uint8_t matched_row = 1;
constexpr std::uint8_t matched_key = 2;

bool keeps_unmatched(MergeJoinMode mode, int side) noexcept {
    return side == left_side ? keeps_unmatched_left(mode) : keeps_unmatched_right(mode);
}

bool is_semi(MergeJoinMode mode, int side) noexcept {
    return mode == (side == left_side ? MergeJoinMode::LeftSemi : MergeJoinMode::RightSemi);
}

bool is_anti(MergeJoinMode mode, int side) noexcept {
    return mode == (side == left_side ? MergeJoinMode::LeftAnti : MergeJoinMode::RightAnti);
}

// Whether a row of this side that matches nothing is output, so a row with a NULL key must be kept.
bool outputs_unmatched(MergeJoinMode mode, int side) noexcept {
    return keeps_unmatched(mode, side) || is_anti(mode, side);
}

// Whether a build row must remember that a probe row matched it, to decide its output after the probe.
bool tracks_matches(MergeJoinMode mode, int side) noexcept {
    return outputs_unmatched(mode, side) || is_semi(mode, side);
}

// Hashes non-NULL key values as comparisons see them, so -0.0 and 0.0 hash alike and so do all NaNs.
// Each pass hashes under its own seed, so keys that share a partition in one pass spread out in the next.
std::uint64_t key_hash(const Row& row, const SortKey& key, std::uint64_t seed) {
    std::uint64_t hash = seed;
    for (const auto& column : key) {
        const auto& storage = row.value(column.index).storage();
        if (const auto* integer = std::get_if<std::int64_t>(&storage)) {
            hash = mix64(hash ^ static_cast<std::uint64_t>(*integer));
        } else if (const auto* real = std::get_if<double>(&storage)) {
            const double number = std::isnan(*real) ? std::numeric_limits<double>::quiet_NaN() : *real == 0.0 ? 0.0 : *real;
            hash = mix64(hash ^ std::bit_cast<std::uint64_t>(number));
        } else if (const auto* flag = std::get_if<bool>(&storage)) {
            hash = mix64(hash ^ (*flag ? 2 : 1));
        } else {
            const auto& text = std::get<ValueString>(storage);
            hash = mix64(hash ^ text.size());
            for (std::size_t i = 0; i < text.size(); i += 8) {
                std::uint64_t chunk = 0;
                std::memcpy(&chunk, text.data() + i, std::min<std::size_t>(8, text.size() - i));
                hash = mix64(hash ^ chunk);
            }
        }
        hash = mix64(hash + 0x9e3779b97f4a7c15ULL);
    }
    return hash;
}

// Budgeted bytes a row holds: its value array and its long strings' buffers, each with an allocation header.
std::size_t row_bytes(const Row& row) {
    std::size_t bytes = row.column_count() * sizeof(Value) + allocation_slack_bytes;
    for (std::size_t i = 0; i < row.column_count(); i++) {
        const auto* text = std::get_if<ValueString>(&row.value(i).storage());
        if (text && text->size() > inline_string_limit) {
            bytes += text->size() + 1 + allocation_slack_bytes;
        }
    }
    return bytes;
}

// The memory a vector's next push takes while it reallocates, or 0 when it has room.
std::size_t growth_bytes(std::size_t size, std::size_t capacity, std::size_t element) noexcept {
    return size < capacity ? 0 : std::max<std::size_t>(1, 2 * capacity) * element + allocation_slack_bytes;
}

// One side of a partition moved to a run file, with what a later pass needs to know about its rows.
struct SpillFile {
    SpillFile(TempRunFile created, MemoryReservation charge, bool keyed)
        : file(std::move(created)), path_charge(std::move(charge)), single_key(keyed) {}

    TempRunFile file;
    MemoryReservation path_charge;
    std::unique_ptr<RunWriter> writer;
    // The first row, kept while writing to tell whether every row shares its key.
    std::optional<Row> first;
    bool single_key;
    // Whether some row found a match before its partition moved, which a semi join must still output.
    bool any_matched = false;
    std::uint64_t rows = 0;
    std::uint64_t bytes = 0;
};

// One partition of a pass: build rows in memory with their hashes and, once indexed, a chain of distinct keys per bucket.
// Each key in a chain lists the rows that repeat it.
// A partition that ran out of memory holds run files of its rows on each side instead.
struct Partition {
    explicit Partition(MemoryBudget& memory)
        : rows(BudgetAllocator<Row>{memory}), hashes(BudgetAllocator<std::uint64_t>{memory}),
          heads(BudgetAllocator<std::size_t>{memory}), next(BudgetAllocator<std::size_t>{memory}),
          same(BudgetAllocator<std::size_t>{memory}), matched(BudgetAllocator<std::uint8_t>{memory}) {}

    BudgetedRows rows;
    Hashes hashes;
    Links heads;
    Links next;
    Links same;
    Flags matched;
    std::size_t bytes = 0;
    std::optional<SpillFile> files[2];
    // Memory a spilled partition keeps for its probe file's writer, so another operator cannot take it, and that writer's buffer.
    MemoryReservation probe_writer;
    std::size_t probe_buffer = 0;
};

using Partitions = std::vector<Partition, BudgetAllocator<Partition>>;

// A spilled partition's two sides, joined by a later pass.
struct Task {
    std::optional<SpillFile> files[2];
    std::size_t level = 0;
};

using Tasks = std::vector<Task, BudgetAllocator<Task>>;

// Reads a partition file's row and the flag after its columns that tells whether the row already found a match.
bool read_flagged(RunReader& reader, Row& row, bool& matched) {
    if (!reader.next(row)) {
        return false;
    }
    auto values = row.take_values();
    matched = std::get<bool>(values.back().storage());
    values.pop_back();
    row = Row::from_storage(std::move(values));
    return true;
}

// A side's columns followed by the flag its partition files add.
Schema flagged(const Schema& schema) {
    std::vector<Column> columns;
    for (std::size_t i = 0; i < schema.column_count(); i++) {
        columns.push_back(schema.column(i));
    }
    columns.emplace_back("matched", DataType::Boolean);
    return Schema{std::move(columns)};
}

// Rows a pass reads on one side: a child iterator in the first pass, then a partition's run file, removed once read.
struct Source {
    Iterator* child = nullptr;
    std::optional<SpillFile> file;
    std::unique_ptr<RunReader> reader;

    bool next(Row& row, bool& matched) {
        matched = false;
        if (child) {
            return child->next(row);
        }
        return reader && read_flagged(*reader, row, matched);
    }
};

class HashJoinIterator final : public Iterator {
public:
    HashJoinIterator(std::unique_ptr<Iterator> left, std::unique_ptr<Iterator> right, const Schema& left_schema,
                     const Schema& right_schema, const SortKey& left_key, const SortKey& right_key,
                     MergeJoinMode mode, ExecutionContext& context)
        : children_{std::move(left), std::move(right)},
          schemas_{left_schema, right_schema},
          file_schemas_{flagged(left_schema), flagged(right_schema)},
          keys_{left_key, right_key},
          cross_(left_schema, left_key, right_schema, right_key, context.stats()),
          orders_{RowComparator{left_schema, left_key, context.stats()},
                  RowComparator{right_schema, right_key, context.stats()}},
          mode_(mode),
          context_(context),
          parts_(BudgetAllocator<Partition>{context.memory()}),
          tasks_(BudgetAllocator<Task>{context.memory()}),
          chunk_(BudgetAllocator<Row>{context.memory()}) {}

    void open() override {
        if (is_open_) {
            throw std::logic_error("HashJoin iterator is already open");
        }
        try {
            path_length_ = resolved_directory_length(context_.options().temporary_directory) + 64;
            metrics_ = {};
            metrics_index_.reset();
            const std::size_t before = context_.memory().used_bytes();
            children_[left_side]->open();
            left_open_ = true;
            // The table gets at least half the budget, so a left input holding more moves the excess to temporary storage.
            const std::size_t held = context_.memory().used_bytes() - std::min(before, context_.memory().used_bytes());
            const std::size_t share = context_.memory().limit_bytes() / 2;
            if (held > share) {
                (void)children_[left_side]->release_memory(held - share);
            }
            children_[right_side]->open();
            Source build_source;
            build_source.child = children_[right_side].get();
            // An eighth of what is free stays for the operators around this join, so they have room for the rows in flight.
            const std::size_t free = context_.memory().remaining_bytes();
            allowance_ = free - free / 8;
            allowance_cap_ = allowance_;
            start_pass(right_side, 0, allowance_);
            metrics_.partitions = pass_partitions_;
            build(build_source);
            children_[right_side]->close();
            finish_build();
            probe_.child = children_[left_side].get();
            stage_ = Stage::Probe;
            context_.stats().hash_join_metrics.push_back(metrics_);
            metrics_index_ = context_.stats().hash_join_metrics.size() - 1;
            if (holding_) {
                hold_cushion();
            }
            is_open_ = true;
        } catch (...) {
            try {
                release();
            } catch (...) {
                // Preserve the original open failure.
            }
            throw;
        }
    }

    bool next(Row& output) override {
        if (!is_open_) {
            throw std::logic_error("HashJoin iterator is not open");
        }
        if (failed_) {
            throw std::logic_error("HashJoin iterator must be closed after a failure");
        }
        // The held cushion is free while this call runs, for the rows it reads and writes, and held again when it returns a row.
        cushion_hold_.reset();
        try {
            // Each row asked for checks for a pending interrupt, since rows held in memory can join into far more rows than were read.
            check_interrupt();
            const bool more = next_row(output);
            if (more && holding_) {
                hold_cushion();
            }
            return more;
        } catch (...) {
            failed_ = true;
            throw;
        }
    }

    void close() override {
        release();
    }

    // Idle memory beyond an eighth of the budget goes first, then the cushion.
    // While probing, partitions still in memory then move to run files, largest first.
    // The eighth kept for the passes still queued goes only when nothing else covers the request, and then the left input releases what it holds.
    // Freed memory beyond the request stays held, up to that eighth, and the partition whose chain a probe row is walking stays.
    std::size_t release_memory(std::size_t bytes) override {
        if (!is_open_ || failed_) {
            return 0;
        }
        const std::size_t entry = context_.memory().remaining_bytes();
        const auto net = [&] {
            const std::size_t now = context_.memory().remaining_bytes();
            return now > entry ? now - entry : 0;
        };
        const std::size_t floor = context_.memory().limit_bytes() / 8;
        if (idle_.bytes() > (more_passes() ? floor : 0)) {
            const std::size_t excess = idle_.bytes() - (more_passes() ? floor : 0);
            draw_idle(std::min(bytes, excess));
        }
        if (net() < bytes) {
            cushion_hold_.reset();
        }
        try {
            while (stage_ == Stage::Probe && net() < bytes) {
                std::optional<std::size_t> victim;
                for (std::size_t i = 0; i < pass_partitions_; i++) {
                    const bool walking = probe_row_ && i == probe_part_;
                    if (!walking && !parts_[i].files[build_side_] && !parts_[i].rows.empty() &&
                        (!victim || parts_[i].bytes > parts_[*victim].bytes)) {
                        victim = i;
                    }
                }
                // A partition moved out keeps its probe writer's memory, whose buffer takes an eighth of the partition.
                // So it frees at least twice what it keeps.
                if (!victim) {
                    break;
                }
                const int probe_side = 1 - build_side_;
                const std::size_t buffer = std::clamp(parts_[*victim].bytes / 8, minimum_buffer_bytes, write_buffer_);
                const std::size_t kept = path_charge_bytes(path_length_) + allocation_slack_bytes + buffer +
                                         RunWriter::metadata_bytes(file_schemas_[probe_side], path_length_);
                if (parts_[*victim].bytes < 2 * kept) {
                    break;
                }
                const std::size_t before = context_.memory().remaining_bytes();
                try {
                    (void)open_file(parts_[*victim], build_side_, true, write_buffer_);
                } catch (const std::bad_alloc&) {
                    break;
                }
                spill(*victim);
                auto& part = parts_[*victim];
                finish_file(*part.files[build_side_]);
                part.probe_buffer = buffer;
                part.probe_writer = context_.memory().reserve(std::min(kept, context_.memory().remaining_bytes()));
                if (context_.memory().remaining_bytes() <= before) {
                    break;
                }
            }
        } catch (...) {
            failed_ = true;
            throw;
        }
        if (net() < bytes && idle_.bytes() > 0) {
            draw_idle(std::min(bytes - net(), idle_.bytes()));
        }
        if (net() > bytes && idle_.bytes() < floor && more_passes()) {
            add_idle(std::min(net() - bytes, floor - idle_.bytes()));
        }
        // What the caller gets leaves the join's allowance, so no pass takes it back.
        pass_allowance_ -= std::min(pass_allowance_, net());
        allowance_ -= std::min(allowance_, net());
        if (net() < bytes && left_open_) {
            (void)children_[left_side]->release_memory(bytes - net());
        }
        return net();
    }

private:
    enum class Stage { Probe, Finish, NextTask, SingleProbe, SingleCross, SingleFinish, Done };

    // Each pass plans from its allowance: writers get a sixty-fourth of it each and readers a sixteenth, both capped at one page.
    // All of a pass's writers together take at most a quarter, and an eighth stays free for rows in flight.
    void plan_pass() {
        const std::size_t available = pass_allowance_;
        const std::size_t page = std::max(context_.options().page_bytes, minimum_buffer_bytes);
        read_buffer_ = std::clamp<std::size_t>(available / 16, minimum_buffer_bytes, page);
        write_buffer_ = std::clamp<std::size_t>(available / 64, minimum_buffer_bytes, page);
        cushion_ = available / 8;
        const std::size_t writer = std::max(writer_cost(left_side), writer_cost(right_side));
        const std::size_t cap = std::min(maximum_partitions, open_run_file_limit());
        partition_count_ = std::clamp<std::size_t>(available / 4 / writer, 2, std::max<std::size_t>(cap, 2));
    }

    // A later pass uses only memory this join holds, so operators above keep the memory they planned on.
    void begin_allowance(std::size_t allowance) {
        idle_.reset();
        cushion_hold_.reset();
        holding_ = false;
        pass_base_ = context_.memory().used_bytes();
        pass_allowance_ = allowance;
    }

    // Memory the pass may still take: its allowance less what it has taken since it began, and never more than the budget has free.
    [[nodiscard]] std::size_t pass_free() const {
        const std::size_t used = context_.memory().used_bytes();
        const std::size_t taken = used > pass_base_ ? used - pass_base_ : 0;
        const std::size_t left = pass_allowance_ > taken ? pass_allowance_ - taken : 0;
        return std::min(left, context_.memory().remaining_bytes());
    }

    // A later pass plans from the allowance less what the join holds outside passes.
    // Memory that operators above gave back since is taken again, up to the allowance the join opened with.
    // It is taken only while an eighth of the budget stays free, as growing operators leave it.
    [[nodiscard]] std::size_t next_allowance() {
        const std::size_t held = held_between_passes();
        const std::size_t own = allowance_ > held ? allowance_ - held : 0;
        const std::size_t free = context_.memory().remaining_bytes() + idle_.bytes() + cushion_hold_.bytes();
        const std::size_t margin = context_.memory().limit_bytes() / 8;
        const std::size_t cap = allowance_cap_ > held ? allowance_cap_ - held : 0;
        const std::size_t regained = std::min(cap, free > margin ? free - margin : 0);
        if (regained > own) {
            allowance_ = regained + held;
            return regained;
        }
        return own;
    }

    // What this join holds outside any pass: the queued partitions' path charges and its lists' storage, all of which count against its allowance.
    [[nodiscard]] std::size_t held_between_passes() const {
        std::size_t bytes = tasks_.capacity() * sizeof(Task) + parts_.capacity() * sizeof(Partition) +
                            2 * allocation_slack_bytes;
        for (const auto& task : tasks_) {
            for (const auto& file : task.files) {
                bytes += file ? file->path_charge.bytes() : 0;
            }
        }
        return bytes;
    }

    [[nodiscard]] bool more_passes() const {
        return !tasks_.empty() || std::any_of(parts_.begin(), parts_.end(), [&](const Partition& part) {
            return part.files[build_side_].has_value();
        });
    }

    void add_idle(std::size_t bytes) {
        const std::size_t held = idle_.bytes();
        idle_.reset();
        idle_ = context_.memory().reserve(held + bytes);
    }

    void draw_idle(std::size_t bytes) {
        const std::size_t held = idle_.bytes();
        idle_.reset();
        if (held > bytes) {
            idle_ = context_.memory().reserve(held - bytes);
        }
    }

    // Holds the allowance the pass leaves unused while later passes are due, apart from the cushion, which is held only between calls.
    // Both leave a sixteenth of the budget free, so operators around this join, such as another join or a witness, can still take rows.
    void hold_idle() {
        const std::size_t free = std::min(pass_free(), spare());
        if (free > cushion_) {
            add_idle(free - cushion_);
        }
        holding_ = true;
    }

    void hold_cushion() {
        cushion_hold_.reset();
        cushion_hold_ = context_.memory().reserve(std::min({cushion_, pass_free(), spare()}));
    }

    [[nodiscard]] std::size_t spare() const {
        const std::size_t remaining = context_.memory().remaining_bytes();
        const std::size_t margin = context_.memory().limit_bytes() / 16;
        return remaining > margin ? remaining - margin : 0;
    }

    [[nodiscard]] std::size_t writer_cost(int side) const {
        return write_buffer_ + allocation_slack_bytes + RunWriter::metadata_bytes(file_schemas_[side], path_length_) +
               path_charge_bytes(path_length_);
    }

    [[nodiscard]] std::size_t reader_cost(int side) const {
        return read_buffer_ + allocation_slack_bytes + RunReader::metadata_bytes(file_schemas_[side], path_length_);
    }

    [[nodiscard]] HashJoinMetrics& metrics() {
        return metrics_index_ ? context_.stats().hash_join_metrics[*metrics_index_] : metrics_;
    }

    [[nodiscard]] bool key_has_null(const Row& row, int side) const {
        return side == left_side ? cross_.left_key_has_null(row) : cross_.right_key_has_null(row);
    }

    // SQL equality of a left row and a right row, whose keys the callers know are not NULL.
    [[nodiscard]] bool same_key(const Row& row, int side, const Row& other) const {
        return side == left_side ? cross_.compare(row, other) == 0 : cross_.compare(other, row) == 0;
    }

    [[nodiscard]] std::size_t partition_of(std::uint64_t hash) const noexcept {
        return static_cast<std::size_t>(((hash >> 32) * pass_partitions_) >> 32);
    }

    // A pass's seed follows from the context's seed and the pass's depth.
    [[nodiscard]] std::uint64_t pass_seed(std::size_t level) const noexcept {
        return mix64(context_.options().random_seed + 0x9e3779b97f4a7c15ULL * (level + 1));
    }

    // Starts an empty pass of regular partitions and one last partition for build rows whose NULL keys match nothing.
    void start_pass(int build, std::size_t level, std::size_t allowance) {
        parts_.clear();
        begin_allowance(allowance);
        plan_pass();
        build_side_ = build;
        level_ = level;
        seed_ = pass_seed(level);
        pass_partitions_ = partition_count_;
        in_memory_rows_ = 0;
        parts_.reserve(pass_partitions_ + 1);
        for (std::size_t i = 0; i <= pass_partitions_; i++) {
            parts_.emplace_back(context_.memory());
        }
    }

    void build(Source& source) {
        Row row;
        bool matched = false;
        while (source.next(row, matched)) {
            if (level_ == 0) {
                metrics_.build_rows++;
            }
            add_build_row(std::move(row), matched);
        }
    }

    void add_build_row(Row row, bool matched) {
        const int side = build_side_;
        std::uint64_t hash = 0;
        std::size_t index = pass_partitions_;
        if (key_has_null(row, side)) {
            if (!outputs_unmatched(mode_, side)) {
                return;
            }
        } else {
            hash = key_hash(row, keys_[side], seed_);
            index = partition_of(hash);
        }
        make_room(index, row);
        Partition& part = parts_[index];
        if (part.files[side]) {
            write(*part.files[side], side, std::move(row), matched);
            return;
        }
        part.bytes += row_bytes(row) + sizeof(Row) + sizeof(std::uint64_t);
        part.rows.push_back(std::move(row));
        part.hashes.push_back(hash);
        if (tracks_matches(mode_, side)) {
            part.matched.push_back(matched ? matched_row : 0);
        }
        in_memory_rows_++;
    }

    // Spills the largest partitions still in memory until the row fits beside the table's index and what the probe needs.
    // Spilling the row's own partition sends the row to its run file instead.
    void make_room(std::size_t index, const Row& row) {
        while (!parts_[index].files[build_side_] && pass_free() < required(parts_[index], row)) {
            std::size_t victim = index;
            for (std::size_t i = 0; i < parts_.size(); i++) {
                if (!parts_[i].files[build_side_] && parts_[i].bytes > parts_[victim].bytes) {
                    victim = i;
                }
            }
            spill(victim);
        }
    }

    // The table's index takes bucket heads, at most twice the rows, and two links per row, besides a match flag per row when the mode needs one.
    // The rest covers one more writer, the probe side's rows and reader, and the output.
    [[nodiscard]] std::size_t required(const Partition& part, const Row& row) const {
        const std::size_t rows = in_memory_rows_ + 1;
        const std::size_t index = rows * 4 * sizeof(std::size_t) +
                                  parts_.size() * (sizeof(std::size_t) + 2 * allocation_slack_bytes);
        const std::size_t flags = tracks_matches(mode_, build_side_)
                                      ? growth_bytes(part.matched.size(), part.matched.capacity(), 1) : 0;
        const std::size_t room = cushion_ + 4 * row_bytes(row) +
                                 reader_cost(1 - build_side_) + writer_cost(build_side_) + row_bytes(row);
        return growth_bytes(part.rows.size(), part.rows.capacity(), sizeof(Row)) +
               growth_bytes(part.hashes.size(), part.hashes.capacity(), sizeof(std::uint64_t)) + flags + index + room;
    }

    // Moves a partition's build rows, with their match flags, to its run file, opening the file unless releasing memory already did.
    void spill(std::size_t index) {
        Partition& part = parts_[index];
        SpillFile& file = part.files[build_side_] ? *part.files[build_side_]
                                                  : open_file(part, build_side_, index < pass_partitions_, write_buffer_);
        for (std::size_t i = 0; i < part.rows.size(); i++) {
            write(file, build_side_, std::move(part.rows[i]), !part.matched.empty() && part.matched[i] != 0);
        }
        in_memory_rows_ -= part.rows.size();
        BudgetedRows rows{part.rows.get_allocator()};
        part.rows.swap(rows);
        Hashes hashes{part.hashes.get_allocator()};
        part.hashes.swap(hashes);
        Links heads{part.heads.get_allocator()};
        part.heads.swap(heads);
        Links next{part.next.get_allocator()};
        part.next.swap(next);
        Links same{part.same.get_allocator()};
        part.same.swap(same);
        Flags matched{part.matched.get_allocator()};
        part.matched.swap(matched);
        part.bytes = 0;
        metrics().spilled_partitions++;
    }

    // A file of NULL-keyed rows never counts as one key, since NULL keys match nothing.
    SpillFile& open_file(Partition& part, int side, bool keyed, std::size_t buffer) {
        auto file = TempRunFile::create(context_.options().temporary_directory);
        auto charge = context_.memory().reserve(path_charge_bytes(file.path().native().size()));
        auto& spill = part.files[side].emplace(std::move(file), std::move(charge), keyed);
        const std::size_t needed = RunWriter::metadata_bytes(file_schemas_[side], spill.file.path().native().size()) +
                                   allocation_slack_bytes;
        while (buffer > minimum_buffer_bytes && pass_free() < buffer + needed) {
            buffer /= 2;
        }
        try {
            spill.writer = std::make_unique<RunWriter>(spill.file, file_schemas_[side], context_, buffer);
        } catch (...) {
            part.files[side].reset();
            throw;
        }
        return spill;
    }

    void write(SpillFile& file, int side, Row row, bool matched) {
        if (file.rows == 0 && file.single_key) {
            file.first = row.clone(context_.memory());
        } else if (file.single_key && orders_[side].compare(*file.first, row) != 0) {
            file.single_key = false;
            file.first.reset();
        }
        auto values = row.take_values();
        values.emplace_back(matched);
        file.writer->append(Row::from_storage(std::move(values)));
        file.any_matched = file.any_matched || matched;
        file.rows++;
        metrics().spilled_rows++;
    }

    static void finish_file(SpillFile& file) {
        if (file.writer) {
            file.bytes = file.writer->finish().encoded_bytes;
            file.writer.reset();
        }
        file.first.reset();
    }

    // Completes the spilled build files, then indexes every partition still in memory.
    // Each spilled partition keeps the memory its writer freed for its probe file's writer.
    void finish_build() {
        for (auto& part : parts_) {
            if (part.files[build_side_]) {
                finish_file(*part.files[build_side_]);
                part.probe_writer = context_.memory().reserve(
                    std::min(writer_cost(1 - build_side_), context_.memory().remaining_bytes()));
            }
        }
        for (std::size_t p = 0; p < pass_partitions_; p++) {
            auto& part = parts_[p];
            if (part.files[build_side_]) {
                continue;
            }
            // A row whose key is already on its bucket's chain joins that key's list, so a probe compares each key once.
            const std::size_t rows = part.rows.size();
            const std::size_t buckets = std::bit_ceil(std::max<std::size_t>(rows, 1));
            part.heads.assign(buckets, no_row);
            part.next.assign(rows, no_row);
            part.same.assign(rows, no_row);
            for (std::size_t i = 0; i < rows; i++) {
                auto& head = part.heads[part.hashes[i] & (buckets - 1)];
                std::size_t key = head;
                while (key != no_row && (part.hashes[key] != part.hashes[i] ||
                                         orders_[build_side_].compare(part.rows[key], part.rows[i]) != 0)) {
                    key = part.next[key];
                }
                if (key != no_row) {
                    part.same[i] = part.same[key];
                    part.same[key] = i;
                } else {
                    part.next[i] = head;
                    head = i;
                }
            }
        }
        if (more_passes()) {
            hold_idle();
        }
    }

    bool next_row(Row& output) {
        while (true) {
            switch (stage_) {
                case Stage::Probe:
                    if (probe(output)) {
                        return true;
                    }
                    end_probe();
                    break;
                case Stage::Finish: {
                    if (finish(output)) {
                        return true;
                    }
                    parts_.clear();
                    stage_ = Stage::NextTask;
                    break;
                }
                case Stage::NextTask:
                    start_task();
                    break;
                case Stage::SingleProbe:
                    if (single_probe(output)) {
                        return true;
                    }
                    break;
                case Stage::SingleCross:
                    if (single_cross(output)) {
                        return true;
                    }
                    break;
                case Stage::SingleFinish:
                    if (single_finish(output)) {
                        return true;
                    }
                    break;
                case Stage::Done:
                    return false;
            }
        }
    }

    // Returns true with each row the probe side produces, and false once the pass's probe input is exhausted.
    bool probe(Row& output) {
        const int side = 1 - build_side_;
        while (true) {
            if (probe_row_) {
                if (walk_chain(output)) {
                    return true;
                }
                continue;
            }
            Row row;
            bool matched = false;
            if (!probe_.next(row, matched)) {
                return false;
            }
            if (level_ == 0) {
                metrics().probe_rows++;
            }
            if (key_has_null(row, side)) {
                if (emit_unmatched(std::move(row), side, output)) {
                    return true;
                }
                continue;
            }
            const std::uint64_t hash = key_hash(row, keys_[side], seed_);
            const std::size_t index = partition_of(hash);
            Partition& part = parts_[index];
            // Probe files skip the single-key check, whose kept first row would take memory while operators above hold theirs.
            // The build side's files, checked from this join's own memory, already catch a key that partitioning cannot split.
            if (part.files[build_side_]) {
                if (!part.files[side]) {
                    part.probe_writer.reset();
                    (void)open_file(part, side, false, part.probe_buffer > 0 ? part.probe_buffer : write_buffer_);
                }
                write(*part.files[side], side, std::move(row), matched);
                continue;
            }
            // A row that matched before its partition moved is a semi join's result already, and never an anti join's.
            if (matched && is_semi(mode_, side)) {
                output = std::move(row);
                return true;
            }
            if (matched && is_anti(mode_, side)) {
                continue;
            }
            probe_row_ = std::move(row);
            probe_hash_ = hash;
            probe_part_ = index;
            probe_matched_ = matched;
            chain_ = part.heads[hash & (part.heads.size() - 1)];
            group_ = no_row;
        }
    }

    // Walks the probe row's bucket chain to its key, then that key's rows, returning true with each joined row or with the probe row when the mode outputs it.
    // Keys on a chain are distinct, so the walk stops at the first match, and the probe row is released once the rows end or the mode needs no more.
    bool walk_chain(Row& output) {
        const int side = 1 - build_side_;
        Partition& part = parts_[probe_part_];
        while (group_ != no_row || chain_ != no_row) {
            if (group_ == no_row) {
                const std::size_t key = chain_;
                chain_ = part.next[key];
                if (part.hashes[key] == probe_hash_ && same_key(*probe_row_, side, part.rows[key])) {
                    chain_ = no_row;
                    // Semi and anti joins on the build side only flag the key's rows, which one walk does for every later probe row.
                    if (!forms_pairs(mode_) && !part.matched.empty()) {
                        probe_matched_ = true;
                        if (part.matched[key] != matched_key) {
                            for (std::size_t i = key; i != no_row; i = part.same[i]) {
                                part.matched[i] = matched_row;
                            }
                            part.matched[key] = matched_key;
                        }
                        continue;
                    }
                    group_ = key;
                }
                continue;
            }
            const std::size_t i = group_;
            group_ = part.same[i];
            probe_matched_ = true;
            if (!part.matched.empty()) {
                part.matched[i] = matched_row;
            }
            if (forms_pairs(mode_)) {
                output = side == left_side ? joined_row(*probe_row_, part.rows[i], context_.memory())
                                           : joined_row(part.rows[i], *probe_row_, context_.memory());
                return true;
            }
            if (is_semi(mode_, side)) {
                output = std::move(*probe_row_);
                probe_row_.reset();
                return true;
            }
            if (is_anti(mode_, side)) {
                probe_row_.reset();
                return false;
            }
        }
        Row row = std::move(*probe_row_);
        probe_row_.reset();
        return !probe_matched_ && emit_unmatched(std::move(row), side, output);
    }

    // An unmatched row is output padded in outer joins, whole in anti joins, and not at all otherwise.
    bool emit_unmatched(Row row, int side, Row& output) {
        if (keeps_unmatched(mode_, side)) {
            output = side == left_side ? pad_right(std::move(row), schemas_[right_side])
                                       : pad_left(schemas_[left_side], std::move(row), context_.memory());
            return true;
        }
        if (is_anti(mode_, side)) {
            output = std::move(row);
            return true;
        }
        return false;
    }

    // Closes the probe input and queues each spilled partition whose rows can still produce output.
    void end_probe() {
        if (probe_.child) {
            probe_.child->close();
            left_open_ = false;
        }
        probe_ = Source{};
        for (auto& part : parts_) {
            for (auto& file : part.files) {
                if (file) {
                    finish_file(*file);
                }
            }
            if (!part.files[build_side_]) {
                continue;
            }
            Task task;
            task.level = level_ + 1;
            task.files[left_side] = std::exchange(part.files[left_side], std::nullopt);
            task.files[right_side] = std::exchange(part.files[right_side], std::nullopt);
            const auto produces = [&](int side) {
                const auto& file = task.files[side];
                return file && (outputs_unmatched(mode_, side) || (is_semi(mode_, side) && file->any_matched));
            };
            if ((task.files[left_side] && task.files[right_side]) || produces(left_side) || produces(right_side)) {
                tasks_.push_back(std::move(task));
            }
        }
        finish_part_ = 0;
        finish_row_ = 0;
        stage_ = Stage::Finish;
    }

    // Outputs the build rows of in-memory partitions that the mode keeps: matched ones in semi joins, unmatched ones in outer and anti joins.
    bool finish(Row& output) {
        const bool unmatched_out = outputs_unmatched(mode_, build_side_);
        const bool matched_out = is_semi(mode_, build_side_);
        if (!unmatched_out && !matched_out) {
            return false;
        }
        for (; finish_part_ < parts_.size(); finish_part_++, finish_row_ = 0) {
            auto& part = parts_[finish_part_];
            while (finish_row_ < part.rows.size()) {
                const std::size_t i = finish_row_++;
                const bool matched = !part.matched.empty() && part.matched[i] != 0;
                // Rows leave as copies, so the table's memory stays this join's for the next pass.
                if (matched && matched_out) {
                    output = part.rows[i].clone(context_.memory());
                    return true;
                }
                if (!matched && unmatched_out && emit_unmatched(part.rows[i].clone(context_.memory()), build_side_, output)) {
                    return true;
                }
            }
        }
        return false;
    }

    // Opens a later pass over the most recently queued partition, or ends the join when none is left.
    void start_task() {
        if (tasks_.empty()) {
            release_work();
            stage_ = Stage::Done;
            return;
        }
        const std::size_t allowance = next_allowance();
        Task task = std::move(tasks_.back());
        tasks_.pop_back();
        if (task.level > maximum_depth) {
            throw std::runtime_error("HashJoin keys still shared a partition after " + std::to_string(maximum_depth) +
                                     " partitioning passes");
        }
        const auto rows = [&](int side) { return task.files[side] ? task.files[side]->rows : 0; };
        const auto bytes = [&](int side) { return task.files[side] ? task.files[side]->bytes : 0; };
        const auto single = [&](int side) { return task.files[side] && task.files[side]->single_key; };
        // Only build sides are checked for a single key, so at most one side of a partition is known to hold one key.
        if (rows(left_side) > 0 && rows(right_side) > 0 && (single(left_side) || single(right_side))) {
            start_single(std::move(task), single(left_side) ? left_side : right_side, allowance);
            return;
        }
        // The smaller side builds, so an empty side builds nothing and the other side's rows stream through unmatched.
        const int builder = bytes(left_side) < bytes(right_side) ? left_side : right_side;
        metrics().partition_passes++;
        metrics().deepest_pass = std::max<std::uint64_t>(metrics().deepest_pass, task.level);
        if (builder == left_side && rows(left_side) > 0) {
            metrics().reversed_passes++;
        }
        start_pass(builder, task.level, allowance);
        Source build_source = file_source(std::move(task.files[builder]), builder);
        build(build_source);
        build_source = Source{};
        // The probe reader opens before the idle reserve takes what the build left, since the build kept room for it.
        probe_ = file_source(std::move(task.files[1 - builder]), 1 - builder);
        finish_build();
        stage_ = Stage::Probe;
    }

    [[nodiscard]] Source file_source(std::optional<SpillFile> file, int side) {
        Source source;
        if (file) {
            source.file = std::move(file);
            source.reader = std::make_unique<RunReader>(source.file->file.path(), file_schemas_[side], context_,
                                                        read_buffer_);
        }
        return source;
    }

    // Every row on the single side shares one key, so rows of the other side either match all of them or none.
    void start_single(Task task, int side, std::size_t allowance) {
        metrics().single_key_partitions++;
        parts_.clear();
        begin_allowance(allowance);
        plan_pass();
        single_side_ = side;
        any_match_ = false;
        other_done_ = false;
        {
            RunReader reader{task.files[side]->file.path(), file_schemas_[side], context_, read_buffer_};
            Row first;
            bool matched = false;
            (void)read_flagged(reader, first, matched);
            single_row_ = std::move(first);
        }
        single_file_ = std::move(task.files[side]);
        probe_ = file_source(std::move(task.files[1 - side]), 1 - side);
        hold_idle();
        stage_ = Stage::SingleProbe;
    }

    // Collects the other side's matching rows into a chunk for pairs, and outputs the rest as the mode asks.
    // A chunk that fills memory, or half the pass's allowance, pairs with the single side before more rows are read.
    // The other half stays idle while the chunk pairs, so an operator above can get memory back.
    bool single_probe(Row& output) {
        const int side = 1 - single_side_;
        while (true) {
            Row row;
            bool matched = false;
            if (pending_) {
                row = std::move(*pending_);
                pending_.reset();
            } else if (!probe_.next(row, matched)) {
                probe_ = Source{};
                other_done_ = true;
                start_cross_or_finish();
                return false;
            }
            if (!same_key(row, side, *single_row_)) {
                if (matched ? is_semi(mode_, side) : outputs_unmatched(mode_, side)) {
                    if (matched) {
                        output = std::move(row);
                        return true;
                    }
                    if (emit_unmatched(std::move(row), side, output)) {
                        return true;
                    }
                }
                continue;
            }
            any_match_ = true;
            if (is_semi(mode_, side)) {
                output = std::move(row);
                return true;
            }
            if (!forms_pairs(mode_)) {
                continue;
            }
            const std::size_t growth = growth_bytes(chunk_.size(), chunk_.capacity(), sizeof(Row)) + row_bytes(row);
            const std::size_t needed = growth + cushion_ + 3 * row_bytes(row) + reader_cost(single_side_);
            if (pass_free() < needed) {
                draw_idle(needed - pass_free());
            }
            if (!chunk_.empty() && (pass_free() < needed || chunk_bytes_ + growth > pass_allowance_ / 2)) {
                pending_ = std::move(row);
                start_cross_or_finish();
                return false;
            }
            chunk_bytes_ += growth;
            chunk_.push_back(std::move(row));
        }
    }

    // A semi join reads the single side again for its matched rows, and an outer or anti join does when nothing matched.
    void start_cross_or_finish() {
        if (!chunk_.empty()) {
            cross_reader_.emplace(single_file_->file.path(), file_schemas_[single_side_], context_, read_buffer_);
            cross_row_.reset();
            cross_index_ = 0;
            stage_ = Stage::SingleCross;
            return;
        }
        if (is_semi(mode_, single_side_) || (outputs_unmatched(mode_, single_side_) && !any_match_)) {
            cross_reader_.emplace(single_file_->file.path(), file_schemas_[single_side_], context_, read_buffer_);
            stage_ = Stage::SingleFinish;
            return;
        }
        end_single();
    }

    // Pairs every row of the single side, read once per chunk, with every row of the chunk.
    bool single_cross(Row& output) {
        while (true) {
            if (cross_row_ && cross_index_ < chunk_.size()) {
                const Row& other = chunk_[cross_index_++];
                output = single_side_ == left_side ? joined_row(*cross_row_, other, context_.memory())
                                                   : joined_row(other, *cross_row_, context_.memory());
                return true;
            }
            Row row;
            bool matched = false;
            if (!read_flagged(*cross_reader_, row, matched)) {
                cross_reader_.reset();
                cross_row_.reset();
                BudgetedRows empty{chunk_.get_allocator()};
                chunk_.swap(empty);
                chunk_bytes_ = 0;
                hold_idle();
                if (other_done_) {
                    start_cross_or_finish();
                } else {
                    stage_ = Stage::SingleProbe;
                }
                return false;
            }
            cross_row_ = std::move(row);
            cross_index_ = 0;
        }
    }

    // Every single-side row matched if any other row did, and otherwise only those that matched before their partition moved.
    bool single_finish(Row& output) {
        Row row;
        bool matched = false;
        while (read_flagged(*cross_reader_, row, matched)) {
            if (any_match_ || matched) {
                if (is_semi(mode_, single_side_)) {
                    output = std::move(row);
                    return true;
                }
                continue;
            }
            if (emit_unmatched(std::move(row), single_side_, output)) {
                return true;
            }
        }
        end_single();
        return false;
    }

    void end_single() {
        cross_reader_.reset();
        single_row_.reset();
        single_file_.reset();
        probe_ = Source{};
        hold_idle();
        stage_ = Stage::NextTask;
    }

    // Frees every row, index, reader and run file the passes hold.
    void release_work() {
        idle_.reset();
        cushion_hold_.reset();
        holding_ = false;
        probe_row_.reset();
        pending_.reset();
        cross_row_.reset();
        cross_reader_.reset();
        single_row_.reset();
        single_file_.reset();
        probe_ = Source{};
        Partitions parts{parts_.get_allocator()};
        parts_.swap(parts);
        Tasks tasks{tasks_.get_allocator()};
        tasks_.swap(tasks);
        BudgetedRows chunk{chunk_.get_allocator()};
        chunk_.swap(chunk);
        chunk_bytes_ = 0;
    }

    // Closes both children even when one fails, then reports the first failure.
    void release() {
        release_work();
        stage_ = Stage::Done;
        is_open_ = false;
        failed_ = false;
        left_open_ = false;
        std::exception_ptr failure;
        for (auto& child : children_) {
            try {
                child->close();
            } catch (...) {
                if (!failure) {
                    failure = std::current_exception();
                }
            }
        }
        if (failure) {
            std::rethrow_exception(failure);
        }
    }

    std::unique_ptr<Iterator> children_[2];
    Schema schemas_[2];
    // Partition files add a flag after each side's columns, so a row that found a match before its partition moved keeps that fact.
    Schema file_schemas_[2];
    SortKey keys_[2];
    KeyComparator cross_;
    RowComparator orders_[2];
    MergeJoinMode mode_;
    ExecutionContext& context_;
    HashJoinMetrics metrics_{};
    std::optional<std::size_t> metrics_index_;
    std::size_t read_buffer_ = minimum_buffer_bytes;
    std::size_t write_buffer_ = minimum_buffer_bytes;
    std::size_t cushion_ = 0;
    // Memory this join owns: the pass may take up to its allowance beyond what was in use when it began, and the idle reserve holds what it leaves unused.
    std::size_t pass_allowance_ = 0;
    std::size_t pass_base_ = 0;
    // The memory every pass plans from, set when the join opens, reduced by what releasing memory gives away, and regained when that memory is free again.
    std::size_t allowance_ = 0;
    std::size_t allowance_cap_ = 0;
    // Held between calls while later passes are due: the allowance the pass leaves unused, and the cushion that each call frees while it runs.
    MemoryReservation idle_;
    MemoryReservation cushion_hold_;
    bool holding_ = false;
    std::size_t path_length_ = 0;
    std::size_t partition_count_ = 2;
    // The current pass: its build side, depth, seed and partitions.
    int build_side_ = right_side;
    std::size_t level_ = 0;
    std::uint64_t seed_ = 0;
    std::size_t pass_partitions_ = 2;
    std::size_t in_memory_rows_ = 0;
    Partitions parts_;
    Tasks tasks_;
    Source probe_;
    // The probe row whose bucket chain is being walked.
    std::optional<Row> probe_row_;
    std::uint64_t probe_hash_ = 0;
    std::size_t probe_part_ = 0;
    std::size_t chain_ = no_row;
    std::size_t group_ = no_row;
    bool probe_matched_ = false;
    std::size_t finish_part_ = 0;
    std::size_t finish_row_ = 0;
    // A single-key partition: its side, a row carrying its key, its file, and the other side's chunk of matching rows.
    int single_side_ = right_side;
    std::optional<Row> single_row_;
    std::optional<SpillFile> single_file_;
    BudgetedRows chunk_;
    std::size_t chunk_bytes_ = 0;
    std::optional<Row> pending_;
    std::optional<RunReader> cross_reader_;
    std::optional<Row> cross_row_;
    std::size_t cross_index_ = 0;
    bool any_match_ = false;
    bool other_done_ = false;
    Stage stage_ = Stage::Done;
    bool left_open_ = false;
    bool failed_ = false;
    bool is_open_ = false;
};

Schema make_schema(const Plan* left, const Plan* right, const SortKey& left_key, const SortKey& right_key,
                   MergeJoinMode mode) {
    if (!left || !right) {
        throw std::invalid_argument("HashJoinPlan requires two child plans");
    }
    if (is_set_operation(mode)) {
        throw std::invalid_argument("HashJoinPlan runs joins, so set operations need MergeJoinPlan");
    }
    ExecutionStats unused;
    const KeyComparator validate{left->schema(), left_key, right->schema(), right_key, unused};
    return join_schema(left->schema(), right->schema(), mode);
}

}

HashJoinPlan::HashJoinPlan(std::unique_ptr<Plan> left, std::unique_ptr<Plan> right, SortKey left_key,
                           SortKey right_key, MergeJoinMode mode)
    : left_(std::move(left)),
      right_(std::move(right)),
      left_key_(std::move(left_key)),
      right_key_(std::move(right_key)),
      mode_(mode),
      schema_(make_schema(left_.get(), right_.get(), left_key_, right_key_, mode_)) {}

const Schema& HashJoinPlan::schema() const noexcept {
    return schema_;
}

MergeJoinMode HashJoinPlan::mode() const noexcept {
    return mode_;
}

std::unique_ptr<Iterator> HashJoinPlan::make_iterator(ExecutionContext& context) const {
    auto left = left_->make_iterator(context);
    auto right = right_->make_iterator(context);
    if (!left || !right) {
        throw std::logic_error("HashJoin child plan returned a null iterator");
    }
    return std::make_unique<HashJoinIterator>(std::move(left), std::move(right), left_->schema(), right_->schema(),
                                              left_key_, right_key_, mode_, context);
}

}
