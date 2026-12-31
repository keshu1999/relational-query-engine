#include "rqe/operator/merge_join.hpp"
#include "rqe/execution/budget_allocator.hpp"
#include "rqe/execution/execution_context.hpp"
#include "rqe/execution/interrupt.hpp"
#include "rqe/sort/key_comparator.hpp"
#include "rqe/sort/merge_sort.hpp"
#include "rqe/sort/row_comparator.hpp"
#include "rqe/storage/row_codec.hpp"
#include "rqe/storage/run_file.hpp"
#include "rqe/storage/temp_run_file.hpp"

#include <algorithm>
#include <cstddef>
#include <exception>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace rqe {

namespace {

std::size_t io_buffer_bytes(const ExecutionContext& context) {
    const std::size_t page_bytes = std::max(context.options().page_bytes, allocation_slack_bytes);
    return std::clamp<std::size_t>(context.memory().limit_bytes() / 16, allocation_slack_bytes, page_bytes);
}

// Every key column appears once, at the same position on both sides, so tied keys mean identical rows.
void check_set_operation(const Schema& left, const Schema& right, const SortKey& left_key, const SortKey& right_key) {
    if (left.column_count() != right.column_count()) {
        throw std::invalid_argument("Set operation inputs must have the same number of columns");
    }
    if (left_key.size() != right_key.size()) {
        throw std::invalid_argument("Set operation keys must list every column once, in the same order on both sides");
    }
    std::vector<bool> covered(left.column_count(), false);
    for (std::size_t i = 0; i < left_key.size(); i++) {
        const std::size_t column = left_key[i].index;
        if (column >= covered.size() || right_key[i].index != column || covered[column]) {
            throw std::invalid_argument("Set operation keys must list every column once, in the same order on both sides");
        }
        covered[column] = true;
    }
    if (std::find(covered.begin(), covered.end(), false) != covered.end()) {
        throw std::invalid_argument("Set operation keys must cover every column");
    }
}

Schema make_schema(const Plan* left, const Plan* right, const SortKey& left_key, const SortKey& right_key,
                   MergeJoinMode mode) {
    if (!left || !right) {
        throw std::invalid_argument("MergeJoinPlan requires two child plans");
    }
    const auto& left_schema = left->schema();
    const auto& right_schema = right->schema();
    // A set operation's inputs must match column for column, which explains a mismatch better than the key check would.
    if (is_set_operation(mode)) {
        check_set_operation(left_schema, right_schema, left_key, right_key);
    }
    ExecutionStats unused;
    const KeyComparator validate{left_schema, left_key, right_schema, right_key, unused};

    if (!is_set_operation(mode)) {
        return join_schema(left_schema, right_schema, mode);
    }
    std::vector<Column> columns;
    for (std::size_t i = 0; i < left_schema.column_count(); i++) {
        auto column = left_schema.column(i);
        column.nullable = column.nullable || right_schema.column(i).nullable;
        columns.push_back(std::move(column));
    }
    return Schema{std::move(columns)};
}

// One right-side group of tied keys, replayed for each matching left row, that moves to a run file when memory runs short.
class GroupBuffer {
public:
    GroupBuffer(Schema schema, ExecutionContext& context)
        : schema_(std::move(schema)), context_(context), rows_(BudgetAllocator<Row>{context.memory()}) {}

    void clear() noexcept {
        reader_.reset();
        writer_.reset();
        file_.reset();
        first_.reset();
        replayed_ = Row{};
        BudgetedRows empty{rows_.get_allocator()};
        rows_.swap(empty);
        position_ = 0;
    }

    void append(Row row) {
        if (!file_ && must_spill(row)) {
            spill();
        }
        if (writer_) {
            if (!first_) {
                first_ = row.clone(context_.memory());
            }
            writer_->append(row);
        } else {
            rows_.push_back(std::move(row));
        }
    }

    void seal() {
        if (writer_) {
            (void)writer_->finish();
            writer_.reset();
        }
    }

    [[nodiscard]] const Row& first() const {
        return first_ ? *first_ : rows_.front();
    }

    void rewind() {
        position_ = 0;
        if (file_) {
            reader_.reset();
            reader_ = std::make_unique<RunReader>(file_->path(), schema_, context_, spill_buffer_bytes_);
        }
    }

    [[nodiscard]] const Row* next() {
        if (!file_) {
            return position_ < rows_.size() ? &rows_[position_++] : nullptr;
        }
        if (reader_ && reader_->next(replayed_)) {
            return &replayed_;
        }
        reader_.reset();
        return nullptr;
    }

private:
    // Spills unless memory still leaves room for this row, the next input rows, an output row, and the smallest buffers a spill and its replays need.
    // Reserving full-size buffers instead would spill every small group whenever the inputs hold most of memory.
    [[nodiscard]] bool must_spill(const Row& row) const {
        const std::size_t encoded = RowCodec::encoded_size(row, schema_);
        const std::size_t row_bound = encoded + allocation_slack_bytes +
                                      schema_.column_count() * (sizeof(Value) + allocation_slack_bytes);
        const std::size_t growth = rows_.size() == rows_.capacity() ? (rows_.size() + 1) * 2 * sizeof(Row) : 0;
        const std::size_t needed = context_.memory().limit_bytes() / 8 + 4 * row_bound + growth +
                                   2 * (RunWriter::metadata_bytes(schema_, 0) + 2 * allocation_slack_bytes);
        return context_.memory().remaining_bytes() < needed;
    }

    // The group's file is written and replayed through buffers of a quarter of what is free, up to the usual size.
    void spill() {
        spill_buffer_bytes_ = std::clamp<std::size_t>(context_.memory().remaining_bytes() / 4, allocation_slack_bytes,
                                                      io_buffer_bytes(context_));
        file_.emplace(TempRunFile::create(context_.options().temporary_directory));
        writer_ = std::make_unique<RunWriter>(*file_, schema_, context_, spill_buffer_bytes_);
        for (const auto& row : rows_) {
            writer_->append(row);
        }
        if (!rows_.empty()) {
            first_ = std::move(rows_.front());
        }
        BudgetedRows empty{rows_.get_allocator()};
        rows_.swap(empty);
    }

    Schema schema_;
    ExecutionContext& context_;
    BudgetedRows rows_;
    // The group's first row, kept in memory for key comparisons once the group spills.
    std::optional<Row> first_;
    std::optional<TempRunFile> file_;
    std::unique_ptr<RunWriter> writer_;
    std::unique_ptr<RunReader> reader_;
    Row replayed_;
    std::size_t position_ = 0;
    std::size_t spill_buffer_bytes_ = allocation_slack_bytes;
};

struct MergeInput {
    MergeInput(std::unique_ptr<Iterator> iterator, const Schema& schema, const SortKey& key, ExecutionStats& stats,
               const char* name)
        : child(std::move(iterator)), order(schema, key, stats), name(name) {}

    std::unique_ptr<Iterator> child;
    RowComparator order;
    // The input's next unconsumed row, empty once the input is exhausted.
    std::optional<Row> current;
    const char* name;
};

class MergeJoinIterator final : public Iterator {
public:
    MergeJoinIterator(std::unique_ptr<Iterator> left, std::unique_ptr<Iterator> right, const Schema& left_schema,
                      const Schema& right_schema, const SortKey& left_key, const SortKey& right_key,
                      MergeJoinMode mode, ExecutionContext& context)
        : left_(std::move(left), left_schema, left_key, context.stats(), "left"),
          right_(std::move(right), right_schema, right_key, context.stats(), "right"),
          left_schema_(left_schema),
          right_schema_(right_schema),
          cross_(left_schema, left_key, right_schema, right_key, context.stats()),
          mode_(mode),
          context_(context),
          group_(right_schema, context) {}

    void open() override {
        if (is_open_) {
            throw std::logic_error("MergeJoin iterator is already open");
        }
        try {
            const std::size_t before = context_.memory().used_bytes();
            left_.child->open();
            // The right input gets at least half the budget, so a left input holding more moves the excess to temporary storage.
            const std::size_t held = context_.memory().used_bytes() - std::min(before, context_.memory().used_bytes());
            const std::size_t share = context_.memory().limit_bytes() / 2;
            if (held > share) {
                (void)left_.child->release_memory(held - share);
            }
            right_.child->open();
            fill(left_);
            fill(right_);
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
            throw std::logic_error("MergeJoin iterator is not open");
        }
        if (failed_) {
            throw std::logic_error("MergeJoin iterator must be closed after a failure");
        }
        try {
            // Each row asked for checks for a pending interrupt, since rows held in memory can join into far more rows than were read.
            check_interrupt();
            return is_set_operation(mode_) ? next_set_row(output) : next_join_row(output);
        } catch (...) {
            failed_ = true;
            throw;
        }
    }

    void close() override {
        release();
    }

    std::size_t release_memory(std::size_t bytes) override {
        if (!is_open_) {
            return 0;
        }
        const std::size_t freed = left_.child->release_memory(bytes);
        return freed >= bytes ? freed : freed + right_.child->release_memory(bytes - freed);
    }

private:
    void fill(MergeInput& input) {
        Row row;
        if (input.child->next(row)) {
            input.current = std::move(row);
        } else {
            input.current.reset();
        }
    }

    // Returns the current row and pulls the next, rejecting input that goes backwards on its key.
    Row take(MergeInput& input) {
        Row taken = std::move(*input.current);
        input.current.reset();
        Row row;
        if (input.child->next(row)) {
            if (input.order.compare(taken, row) > 0) {
                throw std::logic_error(std::string{"MergeJoin "} + input.name + " input is not sorted on its key");
            }
            input.current = std::move(row);
        }
        return taken;
    }

    // Like take, but also skips the following rows whose keys tie with the returned one.
    Row take_distinct(MergeInput& input) {
        Row taken = std::move(*input.current);
        input.current.reset();
        Row row;
        while (input.child->next(row)) {
            const int order = input.order.compare(taken, row);
            if (order > 0) {
                throw std::logic_error(std::string{"MergeJoin "} + input.name + " input is not sorted on its key");
            }
            if (order < 0) {
                input.current = std::move(row);
                break;
            }
        }
        return taken;
    }

    bool next_join_row(Row& output) {
        while (true) {
            if (producing_) {
                if (const Row* right = group_.next()) {
                    output = joined_row(*left_.current, *right, context_.memory());
                    return true;
                }
                // This left row has met the whole group, and the next left row replays it if its key ties.
                (void)take(left_);
                if (left_.current && !cross_.left_key_has_null(*left_.current) &&
                    cross_.compare(*left_.current, group_.first()) == 0) {
                    group_.rewind();
                    continue;
                }
                producing_ = false;
                group_.clear();
                continue;
            }
            if (!left_.current && !right_.current) {
                return false;
            }
            int order = !left_.current ? 1 : !right_.current ? -1 : cross_.compare(*left_.current, *right_.current);
            // Tied keys with NULLs are not SQL-equal: the left row is unmatched, and the right row follows.
            if (order == 0 && cross_.left_key_has_null(*left_.current)) {
                order = -1;
            }
            if (order < 0) {
                Row row = take(left_);
                if (keeps_unmatched_left(mode_)) {
                    output = pad_right(std::move(row), right_schema_);
                    return true;
                }
                if (mode_ == MergeJoinMode::LeftAnti) {
                    output = std::move(row);
                    return true;
                }
                continue;
            }
            if (order > 0) {
                Row row = take(right_);
                if (keeps_unmatched_right(mode_)) {
                    output = pad_left(left_schema_, std::move(row), context_.memory());
                    return true;
                }
                if (mode_ == MergeJoinMode::RightAnti) {
                    output = std::move(row);
                    return true;
                }
                continue;
            }
            switch (mode_) {
                case MergeJoinMode::LeftSemi:
                    output = take(left_);
                    return true;
                case MergeJoinMode::RightSemi:
                    output = take(right_);
                    return true;
                case MergeJoinMode::LeftAnti:
                    (void)take(left_);
                    continue;
                case MergeJoinMode::RightAnti:
                    (void)take(right_);
                    continue;
                default:
                    load_group();
                    producing_ = true;
                    continue;
            }
        }
    }

    // Emits each distinct row at most once.
    bool next_set_row(Row& output) {
        while (true) {
            if (!left_.current && !right_.current) {
                return false;
            }
            const int order = !left_.current ? 1 : !right_.current ? -1 :
                cross_.compare(*left_.current, *right_.current);
            if (order < 0) {
                Row row = take_distinct(left_);
                if (mode_ != MergeJoinMode::Intersect) {
                    output = std::move(row);
                    return true;
                }
                continue;
            }
            if (order > 0) {
                Row row = take_distinct(right_);
                if (mode_ == MergeJoinMode::Union) {
                    output = std::move(row);
                    return true;
                }
                continue;
            }
            Row row = take_distinct(left_);
            (void)take_distinct(right_);
            if (mode_ != MergeJoinMode::Except) {
                output = std::move(row);
                return true;
            }
        }
    }

    void load_group() {
        group_.clear();
        group_.append(take(right_));
        while (right_.current && right_.order.compare(group_.first(), *right_.current) == 0) {
            group_.append(take(right_));
        }
        group_.seal();
        group_.rewind();
    }

    // Closes both children even when one fails, then reports the first failure.
    void release() {
        producing_ = false;
        failed_ = false;
        group_.clear();
        left_.current.reset();
        right_.current.reset();
        is_open_ = false;
        std::exception_ptr failure;
        for (auto* input : {&left_, &right_}) {
            try {
                input->child->close();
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

    MergeInput left_;
    MergeInput right_;
    Schema left_schema_;
    Schema right_schema_;
    KeyComparator cross_;
    MergeJoinMode mode_;
    ExecutionContext& context_;
    GroupBuffer group_;
    bool producing_ = false;
    bool failed_ = false;
    bool is_open_ = false;
};

}

Schema join_schema(const Schema& left, const Schema& right, MergeJoinMode mode) {
    switch (mode) {
        case MergeJoinMode::LeftSemi:
        case MergeJoinMode::LeftAnti:
            return left;
        case MergeJoinMode::RightSemi:
        case MergeJoinMode::RightAnti:
            return right;
        case MergeJoinMode::Inner:
        case MergeJoinMode::LeftOuter:
        case MergeJoinMode::RightOuter:
        case MergeJoinMode::FullOuter: {
            std::vector<Column> columns;
            for (std::size_t i = 0; i < left.column_count(); i++) {
                auto column = left.column(i);
                column.nullable = column.nullable || keeps_unmatched_right(mode);
                columns.push_back(std::move(column));
            }
            for (std::size_t i = 0; i < right.column_count(); i++) {
                auto column = right.column(i);
                column.nullable = column.nullable || keeps_unmatched_left(mode);
                columns.push_back(std::move(column));
            }
            return Schema{std::move(columns)};
        }
        case MergeJoinMode::Intersect:
        case MergeJoinMode::Union:
        case MergeJoinMode::Except:
            break;
    }
    throw std::invalid_argument("A set operation's schema depends on its keys, so join_schema takes only join modes");
}

Row joined_row(const Row& left, const Row& right, MemoryBudget& memory) {
    RowStorage values{BudgetAllocator<Value>{memory}};
    values.reserve(left.column_count() + right.column_count());
    for (std::size_t i = 0; i < left.column_count(); i++) {
        values.push_back(left.value(i).clone(memory));
    }
    for (std::size_t i = 0; i < right.column_count(); i++) {
        values.push_back(right.value(i).clone(memory));
    }
    return Row::from_storage(std::move(values));
}

Row pad_right(Row left, const Schema& right) {
    auto values = left.take_values();
    values.reserve(values.size() + right.column_count());
    for (std::size_t i = 0; i < right.column_count(); i++) {
        values.push_back(Value::null(right.column(i).type));
    }
    return Row::from_storage(std::move(values));
}

Row pad_left(const Schema& left, Row right, MemoryBudget& memory) {
    auto right_values = right.take_values();
    RowStorage values{BudgetAllocator<Value>{memory}};
    values.reserve(left.column_count() + right_values.size());
    for (std::size_t i = 0; i < left.column_count(); i++) {
        values.push_back(Value::null(left.column(i).type));
    }
    for (auto& value : right_values) {
        values.push_back(std::move(value));
    }
    return Row::from_storage(std::move(values));
}

MergeJoinPlan::MergeJoinPlan(std::unique_ptr<Plan> left, std::unique_ptr<Plan> right, SortKey left_key,
                             SortKey right_key, MergeJoinMode mode)
    : left_(std::move(left)),
      right_(std::move(right)),
      left_key_(std::move(left_key)),
      right_key_(std::move(right_key)),
      mode_(mode),
      schema_(make_schema(left_.get(), right_.get(), left_key_, right_key_, mode_)) {}

const Schema& MergeJoinPlan::schema() const noexcept {
    return schema_;
}

MergeJoinMode MergeJoinPlan::mode() const noexcept {
    return mode_;
}

std::unique_ptr<Iterator> MergeJoinPlan::make_iterator(ExecutionContext& context) const {
    auto left = left_->make_iterator(context);
    auto right = right_->make_iterator(context);
    if (!left || !right) {
        throw std::logic_error("MergeJoin child plan returned a null iterator");
    }
    return std::make_unique<MergeJoinIterator>(std::move(left), std::move(right), left_->schema(), right_->schema(),
                                               left_key_, right_key_, mode_, context);
}

}
