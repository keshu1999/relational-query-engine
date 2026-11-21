#include "rqe/operator/limit.hpp"
#include "rqe/data/row.hpp"
#include "rqe/execution/iterator.hpp"

#include <stdexcept>
#include <string>
#include <utility>

namespace rqe {

namespace {

class LimitIterator final : public Iterator {
public:
    LimitIterator(std::unique_ptr<Iterator> child, std::optional<std::uint64_t> limit, std::uint64_t offset)
        : child_(std::move(child)), limit_(limit), offset_(offset) {}

    void open() override {
        if (is_open_) {
            throw std::logic_error("Limit iterator is already open");
        }
        child_->open();
        is_open_ = true;
        child_open_ = true;
        emitted_ = 0;
        skipped_ = 0;
    }

    bool next(Row& output) override {
        if (!is_open_) {
            throw std::logic_error("Limit iterator is not open");
        }
        if (!child_open_) {
            return false;
        }
        if (limit_ && emitted_ >= *limit_) {
            finish();
            return false;
        }
        Row row;
        while (skipped_ < offset_) {
            if (!child_->next(row)) {
                finish();
                return false;
            }
            skipped_++;
        }
        if (!child_->next(row)) {
            finish();
            return false;
        }
        emitted_++;
        output = std::move(row);
        return true;
    }

    void close() override {
        finish();
        is_open_ = false;
    }

    std::size_t release_memory(std::size_t bytes) override {
        return child_open_ ? child_->release_memory(bytes) : 0;
    }

private:
    void finish() {
        if (child_open_) {
            child_open_ = false;
            child_->close();
        }
    }

    std::unique_ptr<Iterator> child_;
    std::optional<std::uint64_t> limit_;
    std::uint64_t offset_;
    std::uint64_t emitted_ = 0;
    std::uint64_t skipped_ = 0;
    bool is_open_ = false;
    bool child_open_ = false;
};

class ConcatIterator final : public Iterator {
public:
    explicit ConcatIterator(std::vector<std::unique_ptr<Iterator>> children) : children_(std::move(children)) {}

    void open() override {
        if (is_open_) {
            throw std::logic_error("Concat iterator is already open");
        }
        current_ = 0;
        is_open_ = true;
        open_current();
    }

    bool next(Row& output) override {
        if (!is_open_) {
            throw std::logic_error("Concat iterator is not open");
        }
        while (current_ < children_.size()) {
            if (children_[current_]->next(output)) {
                return true;
            }
            children_[current_]->close();
            current_open_ = false;
            current_++;
            open_current();
        }
        return false;
    }

    void close() override {
        if (current_open_) {
            current_open_ = false;
            children_[current_]->close();
        }
        is_open_ = false;
    }

    std::size_t release_memory(std::size_t bytes) override {
        return current_open_ ? children_[current_]->release_memory(bytes) : 0;
    }

private:
    void open_current() {
        if (current_ < children_.size()) {
            children_[current_]->open();
            current_open_ = true;
        }
    }

    std::vector<std::unique_ptr<Iterator>> children_;
    std::size_t current_ = 0;
    bool is_open_ = false;
    bool current_open_ = false;
};

Schema concat_schema(const std::vector<std::unique_ptr<Plan>>& children) {
    if (children.empty()) {
        throw std::invalid_argument("ConcatPlan requires at least one child");
    }
    for (const auto& child : children) {
        if (!child) {
            throw std::invalid_argument("ConcatPlan requires non-null children");
        }
    }
    const Schema& first = children.front()->schema();
    std::vector<Column> columns;
    for (std::size_t i = 0; i < first.column_count(); i++) {
        columns.push_back(first.column(i));
    }
    for (const auto& child : children) {
        const Schema& schema = child->schema();
        if (schema.column_count() != columns.size()) {
            throw std::invalid_argument("ConcatPlan children must have the same number of columns");
        }
        for (std::size_t i = 0; i < columns.size(); i++) {
            if (schema.column(i).type != columns[i].type) {
                throw std::invalid_argument("ConcatPlan children differ in the type of column " + std::to_string(i + 1));
            }
            columns[i].nullable = columns[i].nullable || schema.column(i).nullable;
        }
    }
    return Schema{std::move(columns)};
}

}

LimitPlan::LimitPlan(std::unique_ptr<Plan> child, std::optional<std::uint64_t> limit, std::uint64_t offset)
    : child_(std::move(child)), limit_(limit), offset_(offset) {
    if (!child_) {
        throw std::invalid_argument("LimitPlan requires a child plan");
    }
}

const Schema& LimitPlan::schema() const noexcept {
    return child_->schema();
}

std::unique_ptr<Iterator> LimitPlan::make_iterator(ExecutionContext& context) const {
    return std::make_unique<LimitIterator>(child_->make_iterator(context), limit_, offset_);
}

ConcatPlan::ConcatPlan(std::vector<std::unique_ptr<Plan>> children)
    : children_(std::move(children)), schema_(concat_schema(children_)) {}

const Schema& ConcatPlan::schema() const noexcept {
    return schema_;
}

std::unique_ptr<Iterator> ConcatPlan::make_iterator(ExecutionContext& context) const {
    std::vector<std::unique_ptr<Iterator>> iterators;
    for (const auto& child : children_) {
        iterators.push_back(child->make_iterator(context));
    }
    return std::make_unique<ConcatIterator>(std::move(iterators));
}

}
