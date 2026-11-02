#include "common/generated_scan.hpp"

#include "rqe/data/data_type.hpp"
#include "rqe/data/row.hpp"
#include "rqe/execution/execution_context.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <random>
#include <stdexcept>
#include <utility>

// Generates synthetic input data for testing and benchmarking
// Pseudorandom values which are repeated from same seed.

namespace rqe::test {

namespace {

class GeneratedScanIterator final : public Iterator {
public:
    GeneratedScanIterator(
        Schema schema,
        std::size_t row_count,
        ExecutionContext& context
    );

    void open() override;
    [[nodiscard]] bool next(Row& output) override;
    void close() override;

private:
    Value generate_value(const Column& column);

    Schema schema_;
    std::size_t row_count_;
    ExecutionContext& context_;
    std::mt19937_64 random_;        // produces a repeatable pseudorandom sequence from a seed.
    std::size_t position_ = 0;
    bool is_open_ = false;
};

GeneratedScanIterator::GeneratedScanIterator(
    Schema schema,
    std::size_t row_count,
    ExecutionContext& context
) : schema_(std::move(schema)), row_count_(row_count), context_(context),
    random_(context.options().random_seed) {}

Value GeneratedScanIterator::generate_value(const Column& column) {
    if (column.nullable) {
        std::bernoulli_distribution null_distribution(0.1);

        if (null_distribution(random_))
            return Value::null(column.type);
    }

    switch (column.type) {
        case DataType::Int64: {
            std::uniform_int_distribution<std::int64_t> distribution{-1000, 1000};
            return Value{distribution(random_)};
        }

        case DataType::Double: {
            std::uniform_real_distribution<double> distribution{-1000.0, 1000.0};
            return Value{distribution(random_)};
        }

        case DataType::Boolean: {
            std::bernoulli_distribution distribution{0.5};
            return Value{distribution(random_)};
        }

        case DataType::String: {
            std::uniform_int_distribution<int> length_distribution{0, 16};
            std::uniform_int_distribution<int> letter_distribution{0, 25};

            const int length = length_distribution(random_);
            ValueString text{BudgetAllocator<char>{context_.memory()}};
            text.reserve(static_cast<std::size_t>(length));

            for (int i = 0; i < length; i++) {
                text.push_back(static_cast<char>('a' + letter_distribution(random_)));
            }
            return Value{std::move(text)};
        }
    }
    throw std::invalid_argument("Unsupported generated column type");
}

void GeneratedScanIterator::open() {
    if (is_open_) {
        throw std::logic_error("Generated scan iterator is already open");
    }

    random_.seed(context_.options().random_seed);
    position_ = 0;
    is_open_ = true;
}

bool GeneratedScanIterator::next(Row& output) {
    if (!is_open_) {
        throw std::logic_error("Generated scan iterator is not open");
    }

    if (position_ == row_count_) {
        return false;
    }

    RowStorage values{BudgetAllocator<Value>{context_.memory()}};
    values.reserve(schema_.column_count());

    const auto saved_random = random_;

    try {
        for (std::size_t i = 0; i < schema_.column_count(); i++) {
            values.push_back(generate_value(schema_.column(i)));
        }

        output = Row::from_storage(std::move(values));
    } catch (...) {
        random_ = saved_random;
        throw;
    }
    position_++;
    context_.stats().rows_scanned++;

    return true;
}

void GeneratedScanIterator::close() {
    is_open_ = false;
    position_ = 0;
}

}

GeneratedScanPlan::GeneratedScanPlan(Schema schema, std::size_t row_count):
    schema_(std::move(schema)), row_count_(row_count) {}


const Schema& GeneratedScanPlan::schema() const noexcept {
    return schema_;
}

std::unique_ptr<Iterator> GeneratedScanPlan::make_iterator(ExecutionContext& context) const {
    return std::make_unique<GeneratedScanIterator>(
        schema_,
        row_count_,
        context
    );
}

}
