#include "TestPlans.h"

#include "MemHierarchy.h"
#include "witnessing.hpp"

#include "rqe/data/row.hpp"
#include "rqe/data/schema.hpp"
#include "rqe/data/value.hpp"
#include "rqe/execution/budget_allocator.hpp"
#include "rqe/execution/execution_context.hpp"
#include "rqe/execution/iterator.hpp"
#include "rqe/execution/plan.hpp"
#include "rqe/expression/condition.hpp"
#include "rqe/grouping/grouping.hpp"
#include "rqe/operator/filter.hpp"
#include "rqe/operator/hash_join.hpp"
#include "rqe/operator/in_stream.hpp"
#include "rqe/operator/merge_join.hpp"
#include "rqe/operator/sort.hpp"
#include "rqe/project/execution_options.hpp"
#include "rqe/sort/sort_key.hpp"

#include <algorithm>
#include <bit>
#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <random>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>

namespace {

constexpr std::string_view null_text = "\\N";

// Each distinct or grouping witness charges four filters of filter_bits / 8 bytes, so small budgets get smaller filters, as the driver's queries do.
rqe::queries::QueryOptions witnessed_options() {
    rqe::queries::QueryOptions options;
    options.witnessed = true;
    options.witness_filter_bits = std::clamp<std::size_t>(std::bit_floor(std::size_t{MEMORY_SIZE} / 8), 64,
                                                          std::size_t{1} << 15);
    return options;
}

std::size_t column_index(int column, const rqe::Schema& schema) {
    if (column < 0 || static_cast<std::size_t>(column) >= schema.column_count()) {
        throw std::invalid_argument("column " + std::to_string(column) + " is outside the input's " +
                                    std::to_string(schema.column_count()) + " columns");
    }
    return static_cast<std::size_t>(column);
}

// Every sort, grouping and join orders its keys ascending with NULLs last, so their inputs and outputs always agree.
rqe::SortKey sort_key(const std::vector<int>& columns, const rqe::Schema& schema) {
    rqe::SortKey key;
    for (const int column : columns) {
        key.emplace_back(column_index(column, schema));
    }
    return key;
}

std::string text_of(const rqe::Value& value) {
    const auto& storage = value.storage();
    if (const auto* text = std::get_if<rqe::ValueString>(&storage)) {
        return std::string{text->data(), text->size()};
    }
    if (const auto* number = std::get_if<std::int64_t>(&storage)) {
        return std::to_string(*number);
    }
    if (const auto* real = std::get_if<double>(&storage)) {
        char digits[64];
        const auto result = std::to_chars(digits, digits + sizeof digits, *real);
        return std::string{digits, result.ptr};
    }
    return std::get<bool>(storage) ? "true" : "false";
}

// A table's header names its columns, and every value is a string, so numbers sort as strings.
rqe::Schema table_schema(const std::string& path) {
    std::ifstream in{path};
    std::string header;
    if (!in || !std::getline(in, header)) {
        throw std::invalid_argument("cannot read the header line of " + path);
    }
    if (!header.empty() && header.back() == '\r') {
        header.pop_back();
    }
    std::vector<rqe::Column> columns;
    std::size_t start = 0;
    while (true) {
        const std::size_t end = header.find('\t', start);
        columns.emplace_back(header.substr(start, end - start), rqe::DataType::String, true);
        if (end == std::string::npos) {
            break;
        }
        start = end + 1;
    }
    return rqe::Schema{std::move(columns)};
}

// Streams a table in the kit's format, a header line and then tab-separated values with \N for NULL, one row at a time.
// Values are charged to the context's budget like any other scan's.
class TableScanIterator final : public rqe::Iterator {
public:
    TableScanIterator(std::string path, std::size_t columns, rqe::ExecutionContext& context)
        : path_(std::move(path)), columns_(columns), context_(context) {}

    void open() override {
        if (in_.is_open()) {
            throw std::logic_error("table scan is already open");
        }
        in_.open(path_);
        std::string header;
        if (!in_ || !std::getline(in_, header)) {
            in_.close();
            throw std::invalid_argument("cannot read the header line of " + path_);
        }
        line_number_ = 1;
    }

    bool next(rqe::Row& output) override {
        if (!in_.is_open()) {
            throw std::logic_error("table scan is not open");
        }
        std::string line;
        do {
            if (!std::getline(in_, line)) {
                return false;
            }
            line_number_++;
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
        } while (line.empty());
        if (static_cast<std::size_t>(std::count(line.begin(), line.end(), '\t')) + 1 != columns_) {
            throw std::invalid_argument(path_ + " line " + std::to_string(line_number_) + " does not have " +
                                        std::to_string(columns_) + " values");
        }
        rqe::RowStorage values{rqe::BudgetAllocator<rqe::Value>{context_.memory()}};
        values.reserve(columns_);
        std::size_t start = 0;
        for (std::size_t column = 0; column < columns_; column++) {
            const std::size_t end = column + 1 == columns_ ? line.size() : line.find('\t', start);
            const std::string_view field = std::string_view{line}.substr(start, end - start);
            values.push_back(field == null_text ? rqe::Value::null(rqe::DataType::String)
                                                : rqe::Value{field, context_.memory()});
            start = end + 1;
        }
        output = rqe::Row::from_storage(std::move(values));
        context_.stats().rows_scanned++;
        return true;
    }

    void close() override {
        in_.close();
    }

private:
    std::string path_;
    std::size_t columns_;
    rqe::ExecutionContext& context_;
    std::ifstream in_;
    std::uint64_t line_number_ = 0;
};

class TableScanPlan final : public rqe::Plan {
public:
    explicit TableScanPlan(std::string path) : path_(std::move(path)), schema_(table_schema(path_)) {}

    const rqe::Schema& schema() const noexcept override { return schema_; }

    std::unique_ptr<rqe::Iterator> make_iterator(rqe::ExecutionContext& context) const override {
        return std::make_unique<TableScanIterator>(path_, schema_.column_count(), context);
    }

private:
    std::string path_;
    rqe::Schema schema_;
};

// Generates count rows of one string of size random lowercase letters, from the context's seed.
class GeneratedScanIterator final : public rqe::Iterator {
public:
    GeneratedScanIterator(unsigned long count, unsigned size, rqe::ExecutionContext& context)
        : count_(count), size_(size), context_(context), random_(context.options().random_seed) {}

    void open() override {
        if (open_) {
            throw std::logic_error("generated scan is already open");
        }
        open_ = true;
        produced_ = 0;
    }

    bool next(rqe::Row& output) override {
        if (!open_) {
            throw std::logic_error("generated scan is not open");
        }
        if (produced_ == count_) {
            return false;
        }
        std::string letters(size_, 'a');
        for (char& letter : letters) {
            letter = static_cast<char>('a' + random_() % 26);
        }
        rqe::RowStorage values{rqe::BudgetAllocator<rqe::Value>{context_.memory()}};
        values.emplace_back(std::string_view{letters}, context_.memory());
        output = rqe::Row::from_storage(std::move(values));
        produced_++;
        context_.stats().rows_scanned++;
        return true;
    }

    void close() override {
        open_ = false;
    }

private:
    unsigned long count_;
    unsigned size_;
    rqe::ExecutionContext& context_;
    std::mt19937_64 random_;
    unsigned long produced_ = 0;
    bool open_ = false;
};

class GeneratedScanPlan final : public rqe::Plan {
public:
    GeneratedScanPlan(unsigned long count, unsigned size)
        : count_(count), size_(size), schema_({rqe::Column{"value", rqe::DataType::String}}) {}

    const rqe::Schema& schema() const noexcept override { return schema_; }

    std::unique_ptr<rqe::Iterator> make_iterator(rqe::ExecutionContext& context) const override {
        return std::make_unique<GeneratedScanIterator>(count_, size_, context);
    }

private:
    unsigned long count_;
    unsigned size_;
    rqe::Schema schema_;
};

// Passes its input's rows through, writing each to a file in the kit's result format: no header line, tabs between values and \N for NULL.
// The file is created when the iterator opens, so a result with no rows is an empty file.
class TableWriteIterator final : public rqe::Iterator {
public:
    TableWriteIterator(std::unique_ptr<rqe::Iterator> input, std::string path)
        : input_(std::move(input)), path_(std::move(path)) {}

    void open() override {
        out_.open(path_, std::ios::trunc);
        if (!out_) {
            throw std::runtime_error("cannot create " + path_);
        }
        input_->open();
    }

    bool next(rqe::Row& output) override {
        if (!input_->next(output)) {
            if (out_.is_open()) {
                out_.close();
                if (!out_) {
                    throw std::runtime_error("cannot write " + path_);
                }
            }
            return false;
        }
        for (std::size_t i = 0; i < output.column_count(); i++) {
            const auto& value = output.value(i);
            out_ << (i == 0 ? "" : "\t") << (value.is_null() ? std::string{null_text} : text_of(value));
        }
        out_ << '\n';
        return true;
    }

    void close() override {
        if (out_.is_open()) {
            out_.close();
        }
        input_->close();
    }

private:
    std::unique_ptr<rqe::Iterator> input_;
    std::string path_;
    std::ofstream out_;
};

class TableWritePlan final : public rqe::Plan {
public:
    TableWritePlan(std::unique_ptr<rqe::Plan> input, std::string path)
        : input_(std::move(input)), path_(std::move(path)) {}

    const rqe::Schema& schema() const noexcept override { return input_->schema(); }

    std::unique_ptr<rqe::Iterator> make_iterator(rqe::ExecutionContext& context) const override {
        return std::make_unique<TableWriteIterator>(input_->make_iterator(context), path_);
    }

private:
    std::unique_ptr<rqe::Plan> input_;
    std::string path_;
};

// The rows of an engine plan as Records, run in an execution context of its own whose budget is MEMORY_SIZE.
class PlanRows final : public ::Iterator {
public:
    explicit PlanRows(std::unique_ptr<rqe::Plan> plan)
        : context_(std::make_unique<rqe::ExecutionContext>(rqe::project::make_execution_options(MEMORY_SIZE))),
          plan_(std::move(plan)),
          rows_(plan_->make_iterator(*context_)) {
        try {
            rows_->open();
        } catch (...) {
            try {
                rows_->close();
            } catch (...) {
            }
            throw;
        }
    }

    ~PlanRows() override {
        finish();
    }

    // A failure closes and destroys the engine's iterator before it propagates, since the kit drops an iterator whose next() throws without deleting it.
    // That removes the run files and returns the memory the failed plan held.
    Record* next() override {
        if (done_) {
            return nullptr;
        }
        try {
            rqe::Row row;
            if (!rows_->next(row)) {
                done_ = true;
                rows_->close();
                rows_.reset();
                return nullptr;
            }
            std::vector<std::optional<std::string>> values;
            values.reserve(row.column_count());
            for (std::size_t i = 0; i < row.column_count(); i++) {
                const auto& value = row.value(i);
                values.push_back(value.is_null() ? std::nullopt : std::optional<std::string>{text_of(value)});
            }
            return new Record(std::move(values));
        } catch (...) {
            finish();
            throw;
        }
    }

private:
    void finish() noexcept {
        done_ = true;
        if (rows_) {
            try {
                rows_->close();
            } catch (...) {
            }
            rows_.reset();
        }
    }

    std::unique_ptr<rqe::ExecutionContext> context_;
    std::unique_ptr<rqe::Plan> plan_;
    std::unique_ptr<rqe::Iterator> rows_;
    bool done_ = false;
};

rqe::Grouping counting(SortMode mode, int counted, const rqe::Schema& schema) {
    if (mode == DISTINCT) {
        return rqe::Grouping::distinct();
    }
    if (counted == ALL_ROWS) {
        return rqe::Grouping::aggregate({rqe::Aggregate::count_rows("count")});
    }
    return rqe::Grouping::aggregate({rqe::Aggregate::count(column_index(counted, schema), "count")});
}

// COUNT_DISTINCT runs as two operators, a Sort removing duplicates of the keys and the counted column, then an InStream count of that column's non-NULL values.
// Counting rows instead, the Sort removes duplicate rows.
std::unique_ptr<rqe::Plan> count_distinct(std::unique_ptr<rqe::Plan> input, const std::vector<int>& keys, int counted,
                                          bool witnessed) {
    const rqe::Schema schema = input->schema();
    const rqe::SortKey key = sort_key(keys, schema);
    rqe::SortKey distinct_key = key;
    for (std::size_t column = 0; column < schema.column_count(); column++) {
        const bool chosen = counted == ALL_ROWS || column == column_index(counted, schema);
        const bool keyed = std::any_of(key.begin(), key.end(), [&](const rqe::KeyColumn& k) { return k.index == column; });
        if (chosen && !keyed) {
            distinct_key.emplace_back(column);
        }
    }
    rqe::queries::QueryOptions options = witnessed_options();
    options.witnessed = witnessed;
    auto distinct = rqe::queries::witnessed_in_sort(std::move(input), options, distinct_key, rqe::Grouping::distinct());
    return rqe::queries::witnessed_in_stream(std::move(distinct), options, key, counting(COUNT, counted, schema));
}

rqe::MergeJoinMode join_mode(JoinType type) {
    switch (type) {
        case INNER: return rqe::MergeJoinMode::Inner;
        case LEFT_OUTER: return rqe::MergeJoinMode::LeftOuter;
        case RIGHT_OUTER: return rqe::MergeJoinMode::RightOuter;
        case FULL_OUTER: return rqe::MergeJoinMode::FullOuter;
        case LEFT_SEMI: return rqe::MergeJoinMode::LeftSemi;
        case RIGHT_SEMI: return rqe::MergeJoinMode::RightSemi;
        case LEFT_ANTI: return rqe::MergeJoinMode::LeftAnti;
        case RIGHT_ANTI: return rqe::MergeJoinMode::RightAnti;
    }
    throw std::invalid_argument("unknown join type " + std::to_string(static_cast<int>(type)));
}

rqe::MergeJoinMode set_mode(SetType type) {
    switch (type) {
        case INTERSECT: return rqe::MergeJoinMode::Intersect;
        case UNION: return rqe::MergeJoinMode::Union;
        case DIFFERENCE: return rqe::MergeJoinMode::Except;
    }
    throw std::invalid_argument("unknown set operation " + std::to_string(static_cast<int>(type)));
}

// The value as a literal of the column's type, which a table's string columns take as it is.
rqe::Value literal(const std::string& text, const rqe::Column& column) {
    switch (column.type) {
        case rqe::DataType::String:
            return rqe::Value{std::string_view{text}};
        case rqe::DataType::Int64: {
            std::int64_t number = 0;
            const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), number);
            if (error == std::errc{} && end == text.data() + text.size()) {
                return rqe::Value{number};
            }
            break;
        }
        case rqe::DataType::Double: {
            char* end = nullptr;
            const double number = std::strtod(text.c_str(), &end);
            if (!text.empty() && end == text.c_str() + text.size()) {
                return rqe::Value{number};
            }
            break;
        }
        case rqe::DataType::Boolean:
            if (text == "true" || text == "false") {
                return rqe::Value{text == "true"};
            }
            break;
    }
    throw std::invalid_argument("'" + text + "' is not a value of column " + column.name);
}

rqe::RowPredicate predicate(const rqe::Schema& schema, int column, Op op, const std::string& value) {
    const std::size_t index = column_index(column, schema);
    const auto compare = [&](rqe::Comparison comparison) {
        return rqe::Condition::compare(schema, index, comparison, literal(value, schema.column(index))).predicate();
    };
    switch (op) {
        case EQ: return compare(rqe::Comparison::Equal);
        case NE: return compare(rqe::Comparison::NotEqual);
        case LT: return compare(rqe::Comparison::Less);
        case LE: return compare(rqe::Comparison::LessEqual);
        case GT: return compare(rqe::Comparison::Greater);
        case GE: return compare(rqe::Comparison::GreaterEqual);
        case CONTAINS: return rqe::Condition::contains(schema, index, value).predicate();
        case IS_NULL: return rqe::Condition::is_null(schema, index).predicate();
        case NOT_NULL: return (!rqe::Condition::is_null(schema, index)).predicate();
    }
    throw std::invalid_argument("unknown filter operator " + std::to_string(static_cast<int>(op)));
}

}

Iterator* Plan::init() const {
    return new PlanRows(build());
}

namespace cs764_tests {

ScanPlan::ScanPlan(char const* path) : path_(path) {}

ScanPlan::ScanPlan(unsigned long count, unsigned size) : count_(count), size_(size) {}

std::unique_ptr<rqe::Plan> ScanPlan::build() const {
    if (path_) {
        return std::make_unique<TableScanPlan>(*path_);
    }
    return std::make_unique<GeneratedScanPlan>(count_, size_);
}

SortPlan::SortPlan(::Plan* input, std::vector<int> const& keys, SortMode mode, int counted)
    : input_(input), keys_(keys), mode_(mode), counted_(counted) {}

std::unique_ptr<rqe::Plan> SortPlan::build() const { return make(false); }

std::unique_ptr<rqe::Plan> SortPlan::build_witnessed() const { return make(true); }

std::unique_ptr<rqe::Plan> SortPlan::make(bool witnessed) const {
    auto input = input_->build();
    if (mode_ == COUNT_DISTINCT) {
        return count_distinct(std::move(input), keys_, counted_, witnessed);
    }
    const rqe::SortKey key = sort_key(keys_, input->schema());
    rqe::queries::QueryOptions options = witnessed_options();
    options.witnessed = witnessed;
    if (mode_ == PLAIN) {
        return rqe::queries::witnessed_sort(std::move(input), options, key);
    }
    const rqe::Grouping grouping = counting(mode_, counted_, input->schema());
    return rqe::queries::witnessed_in_sort(std::move(input), options, key, grouping);
}

InStreamPlan::InStreamPlan(::Plan* input, std::vector<int> const& keys, SortMode mode, int counted)
    : input_(input), keys_(keys), mode_(mode), counted_(counted) {}

std::unique_ptr<rqe::Plan> InStreamPlan::build() const { return make(false); }

std::unique_ptr<rqe::Plan> InStreamPlan::build_witnessed() const { return make(true); }

std::unique_ptr<rqe::Plan> InStreamPlan::make(bool witnessed) const {
    if (mode_ == PLAIN) {
        throw std::invalid_argument("InStreamPlan removes duplicates or counts, so it needs DISTINCT, COUNT or COUNT_DISTINCT");
    }
    auto input = input_->build();
    if (mode_ == COUNT_DISTINCT) {
        return count_distinct(std::move(input), keys_, counted_, witnessed);
    }
    const rqe::SortKey key = sort_key(keys_, input->schema());
    rqe::queries::QueryOptions options = witnessed_options();
    options.witnessed = witnessed;
    const rqe::Grouping grouping = counting(mode_, counted_, input->schema());
    return rqe::queries::witnessed_in_stream(std::move(input), options, key, grouping);
}

MergeJoinPlan::MergeJoinPlan(::Plan* left, ::Plan* right, std::vector<int> const& leftKeys,
                             std::vector<int> const& rightKeys, JoinType type)
    : left_(left), right_(right), left_keys_(leftKeys), right_keys_(rightKeys), join_(type) {}

MergeJoinPlan::MergeJoinPlan(::Plan* left, ::Plan* right, SetType type) : left_(left), right_(right), set_(type) {}

std::unique_ptr<rqe::Plan> MergeJoinPlan::build() const { return make(false); }

std::unique_ptr<rqe::Plan> MergeJoinPlan::build_witnessed() const { return make(true); }

std::unique_ptr<rqe::Plan> MergeJoinPlan::make(bool witnessed) const {
    auto left = left_->build();
    auto right = right_->build();
    const rqe::SortKey left_key =
        set_ ? rqe::every_column(left->schema().column_count()) : sort_key(left_keys_, left->schema());
    const rqe::SortKey right_key =
        set_ ? rqe::every_column(right->schema().column_count()) : sort_key(right_keys_, right->schema());
    rqe::queries::QueryOptions options = witnessed_options();
    options.witnessed = witnessed;
    return rqe::queries::witnessed_join(std::move(left), std::move(right), left_key, right_key,
                                        set_ ? set_mode(*set_) : join_mode(join_), options);
}

FilterPlan::FilterPlan(::Plan* input, int column, Op op, char const* value)
    : input_(input), column_(column), op_(op), value_(value ? value : "") {}

std::unique_ptr<rqe::Plan> FilterPlan::build() const { return make(false); }

std::unique_ptr<rqe::Plan> FilterPlan::build_witnessed() const { return make(true); }

std::unique_ptr<rqe::Plan> FilterPlan::make(bool witnessed) const {
    auto input = input_->build();
    const rqe::RowPredicate keep = predicate(input->schema(), column_, op_, value_);
    rqe::queries::QueryOptions options = witnessed_options();
    options.witnessed = witnessed;
    return rqe::queries::witnessed_filter(std::move(input), options, keep);
}

WitnessPlan::WitnessPlan(::Plan* input) : input_(input) {}

std::unique_ptr<rqe::Plan> WitnessPlan::build() const { return input_->build_witnessed(); }

WritePlan::WritePlan(::Plan* input, char const* path) : input_(input), path_(path) {}

std::unique_ptr<rqe::Plan> WritePlan::build() const {
    return std::make_unique<TableWritePlan>(input_->build(), path_);
}

HashJoinPlan::HashJoinPlan(::Plan* left, ::Plan* right, std::vector<int> const& leftKeys,
                           std::vector<int> const& rightKeys, JoinType type)
    : left_(left), right_(right), left_keys_(leftKeys), right_keys_(rightKeys), join_(type) {}

std::unique_ptr<rqe::Plan> HashJoinPlan::build() const { return make(false); }

std::unique_ptr<rqe::Plan> HashJoinPlan::build_witnessed() const { return make(true); }

std::unique_ptr<rqe::Plan> HashJoinPlan::make(bool witnessed) const {
    auto left = left_->build();
    auto right = right_->build();
    const rqe::SortKey left_key = sort_key(left_keys_, left->schema());
    const rqe::SortKey right_key = sort_key(right_keys_, right->schema());
    rqe::queries::QueryOptions options = witnessed_options();
    options.witnessed = witnessed;
    return rqe::queries::witnessed_hash_join(std::move(left), std::move(right), left_key, right_key, join_mode(join_),
                                             options);
}

}
