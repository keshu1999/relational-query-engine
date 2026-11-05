#include "query_plans.hpp"

#include "rqe/execution/budget_allocator.hpp"
#include "rqe/execution/execution_context.hpp"

#include <stdexcept>
#include <string>
#include <utility>

namespace rqe::queries {

namespace {

Value a_value(std::int64_t value) {
    return Value{value};
}

Value null_a() {
    return Value::null(DataType::Int64);
}

Value null_b() {
    return Value::null(DataType::String);
}

class GeneratedRelationIterator final : public Iterator {
public:
    GeneratedRelationIterator(std::uint64_t rows, std::uint64_t groups, ExecutionContext& context)
        : rows_(rows), groups_(groups), context_(context) {}

    void open() override {
        if (is_open_) {
            throw std::logic_error("Generated relation iterator is already open");
        }
        position_ = 0;
        is_open_ = true;
    }

    bool next(Row& output) override {
        if (!is_open_) {
            throw std::logic_error("Generated relation iterator is not open");
        }
        if (position_ == rows_) {
            return false;
        }
        const std::uint64_t i = position_;
        const std::uint64_t group = (i * 7919) % groups_;
        RowStorage values{BudgetAllocator<Value>{context_.memory()}};
        values.reserve(2);
        if (i % 5 == 0 || group == 0) {
            values.push_back(null_a());
        } else {
            values.emplace_back(static_cast<std::int64_t>((i * 31) % 50));
        }
        if (i % 19 == 0) {
            values.push_back(null_b());
        } else {
            values.emplace_back("b" + std::to_string(group), context_.memory());
        }
        output = Row::from_storage(std::move(values));
        position_++;
        context_.stats().rows_scanned++;
        return true;
    }

    void close() override {
        is_open_ = false;
    }

private:
    std::uint64_t rows_;
    std::uint64_t groups_;
    ExecutionContext& context_;
    std::uint64_t position_ = 0;
    bool is_open_ = false;
};

class GeneratedRelationPlan final : public Plan {
public:
    GeneratedRelationPlan(std::uint64_t rows, std::uint64_t groups)
        : schema_(grouping_relation_schema()), rows_(rows), groups_(groups) {
        if (groups_ == 0) {
            throw std::invalid_argument("Generated relation requires at least one group");
        }
    }

    const Schema& schema() const noexcept override {
        return schema_;
    }

    std::unique_ptr<Iterator> make_iterator(ExecutionContext& context) const override {
        return std::make_unique<GeneratedRelationIterator>(rows_, groups_, context);
    }

private:
    Schema schema_;
    std::uint64_t rows_;
    std::uint64_t groups_;
};

}

Schema grouping_relation_schema() {
    return Schema{{{"A", DataType::Int64, true}, {"B", DataType::String, true}}};
}

std::vector<Row> grouping_relation_fixture() {
    return {
        Row{{a_value(1), Value{"x"}}}, Row{{null_a(), Value{"y"}}}, Row{{a_value(4), Value{"w"}}},
        Row{{a_value(2), Value{"x"}}}, Row{{a_value(3), null_b()}}, Row{{a_value(1), Value{"x"}}},
        Row{{null_a(), Value{"y"}}}, Row{{a_value(4), Value{"w"}}}, Row{{null_a(), Value{"x"}}},
        Row{{a_value(5), Value{"z"}}}, Row{{null_a(), null_b()}}, Row{{a_value(3), null_b()}},
        Row{{a_value(4), Value{"w"}}},
    };
}

std::unique_ptr<Plan> generated_grouping_relation(std::uint64_t rows, std::uint64_t groups) {
    return std::make_unique<GeneratedRelationPlan>(rows, groups);
}

}
