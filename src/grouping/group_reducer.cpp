#include "rqe/grouping/group_reducer.hpp"
#include "rqe/execution/budget_allocator.hpp"
#include "rqe/sort/row_comparator.hpp"

#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>

namespace rqe {

namespace {

std::int64_t checked_add(std::int64_t left, std::int64_t right) {
    if ((right > 0 && left > std::numeric_limits<std::int64_t>::max() - right) ||
        (right < 0 && left < std::numeric_limits<std::int64_t>::min() - right)) {
        throw std::overflow_error("Aggregate integer overflow");
    }
    return left + right;
}

std::int64_t as_integer(const Value& value) {
    return std::get<std::int64_t>(value.storage());
}

double as_double(const Value& value) {
    return std::get<double>(value.storage());
}

SortKey checked_key(const Schema& input, SortKey key) {
    for (const auto& column : key) {
        if (column.index >= input.column_count()) {
            throw std::invalid_argument("Grouping key column index out of range: " + std::to_string(column.index));
        }
    }
    return key;
}

Grouping checked_grouping(const Schema& input, Grouping grouping) {
    if (grouping.mode == Grouping::Mode::Distinct && !grouping.aggregates.empty()) {
        throw std::invalid_argument("Distinct grouping takes no aggregates");
    }
    if (grouping.mode == Grouping::Mode::Aggregate && !grouping.row_count.empty()) {
        throw std::invalid_argument("A row count column applies only to Distinct, so use COUNT(*) instead");
    }
    for (const auto& aggregate : grouping.aggregates) {
        if (aggregate.function == AggregateFunction::CountRows) {
            continue;
        }
        if (aggregate.column >= input.column_count()) {
            throw std::invalid_argument("Aggregate column index out of range: " + std::to_string(aggregate.column));
        }
        const auto type = input.column(aggregate.column).type;
        const bool numeric = type == DataType::Int64 || type == DataType::Double;
        if ((aggregate.function == AggregateFunction::Sum || aggregate.function == AggregateFunction::Average) &&
            !numeric) {
            throw std::invalid_argument("SUM and AVG require an Int64 or Double column");
        }
    }
    return grouping;
}

SortKey make_intermediate_key(const SortKey& key, const Grouping& grouping) {
    if (grouping.mode == Grouping::Mode::Distinct) {
        return key;
    }
    SortKey intermediate;
    for (std::size_t i = 0; i < key.size(); i++) {
        intermediate.emplace_back(i, key[i].direction, key[i].null_order);
    }
    return intermediate;
}

// A non-nullable input column can never leave a group without a value, so SUM, MIN, MAX and AVG stay non-nullable over it.
std::vector<Column> make_columns(const Schema& input, const SortKey& key, const Grouping& grouping,
                                 bool intermediate) {
    std::vector<Column> columns;
    if (grouping.mode == Grouping::Mode::Distinct) {
        for (std::size_t i = 0; i < input.column_count(); i++) {
            columns.push_back(input.column(i));
        }
        if (!grouping.row_count.empty()) {
            columns.emplace_back(grouping.row_count, DataType::Int64);
        }
        return columns;
    }
    for (const auto& key_column : key) {
        columns.push_back(input.column(key_column.index));
    }
    for (const auto& aggregate : grouping.aggregates) {
        switch (aggregate.function) {
            case AggregateFunction::CountRows:
            case AggregateFunction::Count:
                columns.emplace_back(aggregate.name, DataType::Int64);
                break;
            case AggregateFunction::Sum:
            case AggregateFunction::Min:
            case AggregateFunction::Max: {
                const auto& source = input.column(aggregate.column);
                columns.emplace_back(aggregate.name, source.type, source.nullable);
                break;
            }
            case AggregateFunction::Average:
                if (intermediate) {
                    columns.emplace_back(aggregate.name + ".sum", DataType::Double);
                    columns.emplace_back(aggregate.name + ".count", DataType::Int64);
                } else {
                    columns.emplace_back(aggregate.name, DataType::Double, input.column(aggregate.column).nullable);
                }
                break;
        }
    }
    return columns;
}

}

GroupReducer::GroupReducer(const Schema& input, SortKey key, Grouping grouping)
    : input_schema_(input),
      grouping_(checked_grouping(input, std::move(grouping))),
      key_(checked_key(input, std::move(key))),
      intermediate_key_(make_intermediate_key(key_, grouping_)),
      intermediate_schema_(make_columns(input, key_, grouping_, true)),
      output_schema_(make_columns(input, key_, grouping_, false)) {
    std::size_t column = key_.size();
    for (const auto& aggregate : grouping_.aggregates) {
        state_columns_.push_back(column);
        const bool average = aggregate.function == AggregateFunction::Average;
        has_average_ = has_average_ || average;
        column += average ? 2 : 1;
    }
}

const Schema& GroupReducer::intermediate_schema() const noexcept {
    return intermediate_schema_;
}

const SortKey& GroupReducer::intermediate_key() const noexcept {
    return intermediate_key_;
}

const Schema& GroupReducer::output_schema() const noexcept {
    return output_schema_;
}

Grouping::Mode GroupReducer::mode() const noexcept {
    return grouping_.mode;
}

Row GroupReducer::initialize(Row input, MemoryBudget& budget) const {
    input_schema_.validate(input);
    if (grouping_.mode == Grouping::Mode::Distinct) {
        if (grouping_.row_count.empty()) {
            return input;
        }
        auto values = input.take_values();
        values.emplace_back(std::int64_t{1});
        return Row::from_storage(std::move(values));
    }
    RowStorage values{BudgetAllocator<Value>{budget}};
    values.reserve(intermediate_schema_.column_count());
    for (const auto& key_column : key_) {
        values.push_back(input.value(key_column.index).clone(budget));
    }
    for (const auto& aggregate : grouping_.aggregates) {
        switch (aggregate.function) {
            case AggregateFunction::CountRows:
                values.emplace_back(std::int64_t{1});
                break;
            case AggregateFunction::Count:
                values.emplace_back(std::int64_t{input.value(aggregate.column).is_null() ? 0 : 1});
                break;
            case AggregateFunction::Sum:
            case AggregateFunction::Min:
            case AggregateFunction::Max:
                values.push_back(input.value(aggregate.column).clone(budget));
                break;
            case AggregateFunction::Average: {
                const auto& value = input.value(aggregate.column);
                if (value.is_null()) {
                    values.emplace_back(0.0);
                    values.emplace_back(std::int64_t{0});
                } else {
                    values.emplace_back(value.type() == DataType::Int64 ?
                                            static_cast<double>(as_integer(value)) : as_double(value));
                    values.emplace_back(std::int64_t{1});
                }
                break;
            }
        }
    }
    return Row::from_storage(std::move(values));
}

void GroupReducer::combine(Row& into, Row&& from) const {
    auto source = from.take_values();
    if (grouping_.mode == Grouping::Mode::Distinct && !grouping_.row_count.empty()) {
        const std::size_t count = input_schema_.column_count();
        into.set_value(count, Value{checked_add(as_integer(into.value(count)), as_integer(source[count]))});
    }
    for (std::size_t i = 0; i < grouping_.aggregates.size(); i++) {
        const auto function = grouping_.aggregates[i].function;
        const std::size_t column = state_columns_[i];
        auto& incoming = source[column];
        const auto& current = into.value(column);
        switch (function) {
            case AggregateFunction::CountRows:
            case AggregateFunction::Count:
                into.set_value(column, Value{checked_add(as_integer(current), as_integer(incoming))});
                break;
            case AggregateFunction::Sum:
                if (incoming.is_null()) {
                    break;
                }
                if (current.is_null()) {
                    into.set_value(column, std::move(incoming));
                } else if (current.type() == DataType::Int64) {
                    into.set_value(column, Value{checked_add(as_integer(current), as_integer(incoming))});
                } else {
                    into.set_value(column, Value{as_double(current) + as_double(incoming)});
                }
                break;
            case AggregateFunction::Min:
            case AggregateFunction::Max: {
                if (incoming.is_null()) {
                    break;
                }
                const bool replace = current.is_null() ||
                    (function == AggregateFunction::Min ? compare_values(incoming, current) < 0
                                                        : compare_values(incoming, current) > 0);
                if (replace) {
                    into.set_value(column, std::move(incoming));
                }
                break;
            }
            case AggregateFunction::Average:
                into.set_value(column, Value{as_double(current) + as_double(incoming)});
                into.set_value(column + 1, Value{checked_add(as_integer(into.value(column + 1)),
                                                             as_integer(source[column + 1]))});
                break;
        }
    }
}

Row GroupReducer::finalize(Row intermediate, MemoryBudget& budget) const {
    if (!has_average_) {
        return intermediate;
    }
    auto source = intermediate.take_values();
    RowStorage values{BudgetAllocator<Value>{budget}};
    values.reserve(output_schema_.column_count());
    for (std::size_t i = 0; i < key_.size(); i++) {
        values.push_back(std::move(source[i]));
    }
    for (std::size_t i = 0; i < grouping_.aggregates.size(); i++) {
        const std::size_t column = state_columns_[i];
        if (grouping_.aggregates[i].function != AggregateFunction::Average) {
            values.push_back(std::move(source[column]));
            continue;
        }
        const auto count = as_integer(source[column + 1]);
        if (count == 0) {
            values.push_back(Value::null(DataType::Double));
        } else {
            values.emplace_back(as_double(source[column]) / static_cast<double>(count));
        }
    }
    return Row::from_storage(std::move(values));
}

}
