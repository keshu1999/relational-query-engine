#ifndef RQE_DATA_ROW_HPP
#define RQE_DATA_ROW_HPP

#include "rqe/data/value.hpp"
#include "rqe/execution/budget_allocator.hpp"

#include <cstddef>
#include <vector>

namespace rqe {

using RowStorage = std::vector<Value, BudgetAllocator<Value>>;

class Row {
public:
    Row() = default;
    explicit Row(std::vector<Value> values);

    // Adopt prepared storage, preserving its existing allocators.
    [[nodiscard]] static Row from_storage(RowStorage values);

    // Copy the value array and all string buffers into this budget.
    [[nodiscard]] Row clone(MemoryBudget& budget) const;

    [[nodiscard]] std::size_t column_count() const noexcept;
    [[nodiscard]] const Value& value(std::size_t index) const;

    // Replaces one value, and the caller keeps the row valid for its schema.
    void set_value(std::size_t index, Value value);

    // Moves every value out, leaving this row without columns.
    [[nodiscard]] RowStorage take_values() noexcept;

private:
    RowStorage values_;
};

}

#endif
