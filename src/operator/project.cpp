#include "rqe/operator/project.hpp"
#include "rqe/data/row.hpp"
#include "rqe/execution/budget_allocator.hpp"
#include "rqe/execution/execution_context.hpp"

#include <stdexcept>
#include <string>
#include <utility>

namespace rqe {

namespace {

class ProjectIterator final : public Iterator {
public:
    ProjectIterator(std::unique_ptr<Iterator> child, std::vector<std::size_t> columns, ExecutionContext& context)
        : child_(std::move(child)), columns_(std::move(columns)), last_use_(columns_.size(), true),
          context_(context) {
        for (std::size_t i = 0; i < columns_.size(); i++) {
            for (std::size_t j = i + 1; j < columns_.size(); j++) {
                if (columns_[j] == columns_[i]) {
                    last_use_[i] = false;
                }
            }
        }
    }

    void open() override {
        if (is_open_) {
            throw std::logic_error("Project iterator is already open");
        }
        child_->open();
        is_open_ = true;
    }

    // A value moves at its column's last use, and earlier uses of a repeated column take copies.
    bool next(Row& output) override {
        if (!is_open_) {
            throw std::logic_error("Project iterator is not open");
        }
        Row row;
        if (!child_->next(row)) {
            return false;
        }
        auto values = row.take_values();
        RowStorage projected{BudgetAllocator<Value>{context_.memory()}};
        projected.reserve(columns_.size());
        for (std::size_t i = 0; i < columns_.size(); i++) {
            auto& value = values.at(columns_[i]);
            projected.push_back(last_use_[i] ? std::move(value) : value.clone(context_.memory()));
        }
        output = Row::from_storage(std::move(projected));
        return true;
    }

    void close() override {
        child_->close();
        is_open_ = false;
    }

    std::size_t release_memory(std::size_t bytes) override {
        return is_open_ ? child_->release_memory(bytes) : 0;
    }

private:
    std::unique_ptr<Iterator> child_;
    std::vector<std::size_t> columns_;
    std::vector<bool> last_use_;
    ExecutionContext& context_;
    bool is_open_ = false;
};

std::vector<Column> projected_columns(const Plan* child, const std::vector<std::size_t>& columns) {
    if (!child) {
        throw std::invalid_argument("ProjectPlan requires a child plan");
    }
    if (columns.empty()) {
        throw std::invalid_argument("ProjectPlan requires at least one column");
    }
    std::vector<Column> result;
    for (const auto column : columns) {
        if (column >= child->schema().column_count()) {
            throw std::invalid_argument("Project column index out of range: " + std::to_string(column));
        }
        result.push_back(child->schema().column(column));
    }
    return result;
}

}

ProjectPlan::ProjectPlan(std::unique_ptr<Plan> child, std::vector<std::size_t> columns)
    : child_(std::move(child)), columns_(std::move(columns)), schema_(projected_columns(child_.get(), columns_)) {}

const Schema& ProjectPlan::schema() const noexcept {
    return schema_;
}

std::unique_ptr<Iterator> ProjectPlan::make_iterator(ExecutionContext& context) const {
    auto child = child_->make_iterator(context);
    if (!child) {
        throw std::logic_error("Project child plan returned a null iterator");
    }
    return std::make_unique<ProjectIterator>(std::move(child), columns_, context);
}

const std::vector<std::size_t>& ProjectPlan::columns() const noexcept {
    return columns_;
}

}
