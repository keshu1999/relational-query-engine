#include "rqe/operator/sort.hpp"
#include "rqe/data/schema.hpp"
#include "rqe/execution/execution_context.hpp"
#include "rqe/sort/merge_sort.hpp"

#include <cstddef>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>

namespace rqe {

namespace {

class SortIterator final : public Iterator {
public:
    SortIterator(std::unique_ptr<Iterator> child, Schema schema, SortKey key,
                 ExecutionContext& context)
        : child_(std::move(child)),
          comparator_(std::move(schema), std::move(key), context.stats()),
          rows_(BudgetAllocator<Row>{context.memory()}) {
    }

    void open() override {
        if (is_open_) {
            throw std::logic_error("Sort iterator is already open");
        }

        try {
            child_->open();
            Row row;
            while (child_->next(row)) {
                rows_.push_back(std::move(row));
            }
            child_->close();
            stable_merge_sort(rows_, comparator_);
            position_ = 0;
            is_open_ = true;
        } catch (...) {
            try {
                child_->close();
            } catch (...) {
                // Preserve the original execution failure.
            }
            release_rows();
            throw;
        }
    }

    bool next(Row& output) override {
        if (!is_open_) {
            throw std::logic_error("Sort iterator is not open");
        }
        if (position_ == rows_.size()) {
            return false;
        }
        output = std::move(rows_[position_]);
        position_++;
        return true;
    }

    void close() override {
        release_rows();
        is_open_ = false;
    }

private:
    void release_rows() noexcept {
        BudgetedRows empty{rows_.get_allocator()};
        rows_.swap(empty);
        position_ = 0;
    }

    std::unique_ptr<Iterator> child_;
    RowComparator comparator_;
    BudgetedRows rows_;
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
