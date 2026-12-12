#include "rqe/sql/operators.hpp"
#include "rqe/execution/execution_context.hpp"
#include "rqe/execution/iterator.hpp"
#include "rqe/sort/row_comparator.hpp"

#include <optional>
#include <stdexcept>
#include <utility>

namespace rqe::sql {

namespace {

// Keeps its own schema and expressions, which share the bound trees, so it may outlive its plan.
class ComputeIterator final : public Iterator {
public:
    ComputeIterator(std::unique_ptr<Iterator> child, Schema schema, std::vector<BoundPtr> expressions, ExecutionContext& context)
        : child_(std::move(child)), schema_(std::move(schema)), expressions_(std::move(expressions)), context_(context) {}

    void open() override {
        if (is_open_) {
            throw std::logic_error("Compute iterator is already open");
        }
        child_->open();
        is_open_ = true;
        rownum_ = 0;
    }

    bool next(Row& output) override {
        if (!is_open_) {
            throw std::logic_error("Compute iterator is not open");
        }
        Row row;
        if (!child_->next(row)) {
            return false;
        }
        EvalContext evaluation{context_.memory(), ++rownum_};
        RowStorage values{BudgetAllocator<Value>{context_.memory()}};
        values.reserve(expressions_.size());
        for (std::size_t i = 0; i < expressions_.size(); i++) {
            Value value = coerce(evaluate(*expressions_[i], row, evaluation), schema_.column(i).type, context_.memory());
            if (value.is_null() && !schema_.column(i).nullable) {
                throw std::invalid_argument("NOT NULL constraint failed for column " + schema_.column(i).name);
            }
            values.push_back(std::move(value));
        }
        output = Row::from_storage(std::move(values));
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
    Schema schema_;
    std::vector<BoundPtr> expressions_;
    ExecutionContext& context_;
    std::int64_t rownum_ = 0;
    bool is_open_ = false;
};

class DistinctArgumentIterator final : public Iterator {
public:
    DistinctArgumentIterator(std::unique_ptr<Iterator> child, std::size_t argument, MemoryBudget& budget)
        : child_(std::move(child)), argument_(argument), budget_(budget), previous_(BudgetAllocator<Value>{budget}) {}

    void open() override {
        child_->open();
    }

    bool next(Row& output) override {
        Row row;
        if (!child_->next(row)) {
            return false;
        }
        if (same_key(row)) {
            row.set_value(argument_, Value::null(row.value(argument_).type()));
        } else {
            previous_.clear();
            previous_.reserve(argument_ + 1);
            for (std::size_t i = 0; i <= argument_; i++) {
                previous_.push_back(row.value(i).clone(budget_));
            }
        }
        output = std::move(row);
        return true;
    }

    void close() override {
        RowStorage{previous_.get_allocator()}.swap(previous_);
        child_->close();
    }

    std::size_t release_memory(std::size_t bytes) override {
        return child_->release_memory(bytes);
    }

private:
    bool same_key(const Row& row) const {
        if (previous_.empty()) {
            return false;
        }
        for (std::size_t i = 0; i <= argument_; i++) {
            const auto& a = previous_[i];
            const auto& b = row.value(i);
            if (a.is_null() != b.is_null() || (!a.is_null() && compare_values(a, b) != 0)) {
                return false;
            }
        }
        return true;
    }

    std::unique_ptr<Iterator> child_;
    std::size_t argument_;
    MemoryBudget& budget_;
    RowStorage previous_;
};

Schema masked_schema(const Schema& input, std::size_t argument) {
    if (argument >= input.column_count()) {
        throw std::invalid_argument("DISTINCT argument column is out of range");
    }
    std::vector<Column> columns;
    for (std::size_t i = 0; i < input.column_count(); i++) {
        columns.push_back(input.column(i));
    }
    columns[argument].nullable = true;
    return Schema{std::move(columns)};
}

struct Accumulator {
    std::int64_t count = 0;
    std::int64_t integer_sum = 0;
    double real_sum = 0.0;
    std::optional<Value> extreme;
};

// Keeps its own aggregates and schema, so it may outlive its plan.
class GlobalAggregateIterator final : public Iterator {
public:
    GlobalAggregateIterator(std::unique_ptr<Iterator> child, std::vector<Aggregate> aggregates, Schema schema,
                            ExecutionContext& context)
        : child_(std::move(child)), aggregates_(std::move(aggregates)), schema_(std::move(schema)), context_(context) {}

    void open() override {
        if (is_open_) {
            throw std::logic_error("Aggregate iterator is already open");
        }
        child_->open();
        is_open_ = true;
        done_ = false;
    }

    bool next(Row& output) override {
        if (!is_open_) {
            throw std::logic_error("Aggregate iterator is not open");
        }
        if (done_) {
            return false;
        }
        std::vector<Accumulator> state(aggregates_.size());
        std::int64_t rows = 0;
        Row row;
        while (child_->next(row)) {
            rows++;
            for (std::size_t i = 0; i < aggregates_.size(); i++) {
                add(aggregates_[i], state[i], row);
            }
        }
        done_ = true;
        RowStorage values{BudgetAllocator<Value>{context_.memory()}};
        for (std::size_t i = 0; i < aggregates_.size(); i++) {
            values.push_back(result(aggregates_[i], state[i], rows, schema_.column(i).type));
        }
        output = Row::from_storage(std::move(values));
        return true;
    }

    void close() override {
        child_->close();
        is_open_ = false;
    }

private:
    void add(const Aggregate& aggregate, Accumulator& state, const Row& row) {
        if (aggregate.function == AggregateFunction::CountRows) {
            return;
        }
        const Value& value = row.value(aggregate.column);
        if (value.is_null()) {
            return;
        }
        state.count++;
        switch (aggregate.function) {
            case AggregateFunction::Sum:
            case AggregateFunction::Average:
                if (value.type() == DataType::Int64) {
                    const auto addend = std::get<std::int64_t>(value.storage());
                    if (aggregate.function == AggregateFunction::Sum &&
                        __builtin_add_overflow(state.integer_sum, addend, &state.integer_sum)) {
                        throw std::overflow_error("Aggregate integer overflow");
                    }
                    state.real_sum += static_cast<double>(addend);
                } else {
                    state.real_sum += std::get<double>(value.storage());
                }
                break;
            case AggregateFunction::Min:
            case AggregateFunction::Max: {
                const bool better = !state.extreme || (aggregate.function == AggregateFunction::Min
                                                           ? compare_values(value, *state.extreme) < 0
                                                           : compare_values(value, *state.extreme) > 0);
                if (better) {
                    state.extreme = value.clone(context_.memory());
                }
                break;
            }
            default:
                break;
        }
    }

    Value result(const Aggregate& aggregate, Accumulator& state, std::int64_t rows, DataType type) {
        switch (aggregate.function) {
            case AggregateFunction::CountRows:
                return Value{rows};
            case AggregateFunction::Count:
                return Value{state.count};
            case AggregateFunction::Sum:
                if (state.count == 0) {
                    return Value::null(type);
                }
                return type == DataType::Int64 ? Value{state.integer_sum} : Value{state.real_sum};
            case AggregateFunction::Average:
                return state.count == 0 ? Value::null(DataType::Double)
                                        : Value{state.real_sum / static_cast<double>(state.count)};
            case AggregateFunction::Min:
            case AggregateFunction::Max:
                return state.extreme ? std::move(*state.extreme) : Value::null(type);
        }
        return Value::null(type);
    }

    std::unique_ptr<Iterator> child_;
    std::vector<Aggregate> aggregates_;
    Schema schema_;
    ExecutionContext& context_;
    bool is_open_ = false;
    bool done_ = false;
};

Schema aggregate_schema(const Schema& input, const std::vector<Aggregate>& aggregates) {
    std::vector<Column> columns;
    for (const auto& aggregate : aggregates) {
        switch (aggregate.function) {
            case AggregateFunction::CountRows:
            case AggregateFunction::Count:
                columns.emplace_back(aggregate.name, DataType::Int64, false);
                break;
            case AggregateFunction::Average:
                columns.emplace_back(aggregate.name, DataType::Double, true);
                break;
            default:
                columns.emplace_back(aggregate.name, input.column(aggregate.column).type, true);
                break;
        }
    }
    return Schema{std::move(columns)};
}

}

ComputePlan::ComputePlan(std::unique_ptr<Plan> child, Schema schema, std::vector<BoundPtr> expressions)
    : child_(std::move(child)), schema_(std::move(schema)), expressions_(std::move(expressions)) {
    if (!child_ || expressions_.size() != schema_.column_count()) {
        throw std::invalid_argument("ComputePlan requires a child and one expression per output column");
    }
}

const Schema& ComputePlan::schema() const noexcept {
    return schema_;
}

std::unique_ptr<Iterator> ComputePlan::make_iterator(ExecutionContext& context) const {
    return std::make_unique<ComputeIterator>(child_->make_iterator(context), schema_, expressions_, context);
}

DistinctArgumentPlan::DistinctArgumentPlan(std::unique_ptr<Plan> child, std::size_t argument)
    : child_(child ? std::move(child) : throw std::invalid_argument("DistinctArgumentPlan requires a child")),
      argument_(argument), schema_(masked_schema(child_->schema(), argument_)) {}

const Schema& DistinctArgumentPlan::schema() const noexcept {
    return schema_;
}

std::unique_ptr<Iterator> DistinctArgumentPlan::make_iterator(ExecutionContext& context) const {
    return std::make_unique<DistinctArgumentIterator>(child_->make_iterator(context), argument_, context.memory());
}

GlobalAggregatePlan::GlobalAggregatePlan(std::unique_ptr<Plan> child, std::vector<Aggregate> aggregates)
    : child_(child ? std::move(child) : throw std::invalid_argument("GlobalAggregatePlan requires a child plan")),
      aggregates_(std::move(aggregates)), schema_(aggregate_schema(child_->schema(), aggregates_)) {}

const Schema& GlobalAggregatePlan::schema() const noexcept {
    return schema_;
}

std::unique_ptr<Iterator> GlobalAggregatePlan::make_iterator(ExecutionContext& context) const {
    return std::make_unique<GlobalAggregateIterator>(child_->make_iterator(context), aggregates_, schema_, context);
}

}
