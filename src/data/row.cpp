#include "rqe/data/row.hpp"

#include <cstddef>
#include <iterator>
#include <utility>
#include <vector>

namespace rqe {

Row::Row(std::vector<Value> values)
    : values_(
        std::make_move_iterator(values.begin()),
        std::make_move_iterator(values.end())
    ) {
}

Row Row::from_storage(RowStorage values) {
    Row result;
    result.values_ = std::move(values);
    return result;
}

Row Row::clone(MemoryBudget& budget) const {
    RowStorage values{BudgetAllocator<Value>{budget}};
    values.reserve(values_.size());

    for (const auto& value : values_) {
        values.push_back(value.clone(budget));
    }

    return Row::from_storage(std::move(values));
}

std::size_t Row::column_count() const noexcept {
    return values_.size();
}

const Value& Row::value(std::size_t index) const {
    return values_.at(index);
}

void Row::set_value(std::size_t index, Value value) {
    values_.at(index) = std::move(value);
}

RowStorage Row::take_values() noexcept {
    RowStorage values{values_.get_allocator()};
    values.swap(values_);
    return values;
}

}
