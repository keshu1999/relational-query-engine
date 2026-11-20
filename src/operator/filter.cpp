#include "rqe/operator/filter.hpp"
#include "rqe/sort/row_comparator.hpp"

#include <stdexcept>
#include <utility>

namespace rqe {

namespace {

class FilterIterator final : public Iterator {
public:
    FilterIterator(std::unique_ptr<Iterator> child, RowPredicate predicate)
        : child_(std::move(child)), predicate_(std::move(predicate)) {}

    void open() override {
        if (is_open_) {
            throw std::logic_error("Filter iterator is already open");
        }
        child_->open();
        is_open_ = true;
    }

    bool next(Row& output) override {
        if (!is_open_) {
            throw std::logic_error("Filter iterator is not open");
        }
        Row row;
        while (child_->next(row)) {
            if (predicate_(row)) {
                output = std::move(row);
                return true;
            }
        }
        return false;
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
    RowPredicate predicate_;
    bool is_open_ = false;
};

}

RowPredicate column_equals(std::size_t column, Value literal, const Schema& schema) {
    if (column >= schema.column_count()) {
        throw std::invalid_argument("Filter column index out of range");
    }
    if (literal.is_null()) {
        throw std::invalid_argument("Filter literal must not be NULL, because SQL equality with NULL never matches");
    }
    if (literal.type() != schema.column(column).type) {
        throw std::invalid_argument("Filter literal type differs from the column type");
    }
    return [column, literal = std::move(literal)](const Row& row) {
        const Value& value = row.value(column);
        if (value.is_null()) {
            return false;
        }
        if (value.type() != literal.type()) {
            throw std::invalid_argument("Filter row column type differs from the schema");
        }
        return compare_values(value, literal) == 0;
    };
}

FilterPlan::FilterPlan(std::unique_ptr<Plan> child, RowPredicate predicate)
    : child_(std::move(child)), predicate_(std::move(predicate)) {
    if (!child_) {
        throw std::invalid_argument("FilterPlan requires a child plan");
    }
    if (!predicate_) {
        throw std::invalid_argument("FilterPlan requires a predicate");
    }
}

const Schema& FilterPlan::schema() const noexcept {
    return child_->schema();
}

std::unique_ptr<Iterator> FilterPlan::make_iterator(ExecutionContext& context) const {
    auto child = child_->make_iterator(context);
    if (!child) {
        throw std::logic_error("Filter child plan returned a null iterator");
    }
    return std::make_unique<FilterIterator>(std::move(child), predicate_);
}

}
