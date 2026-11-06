#ifndef RQE_EXAMPLES_GENERATED_RELATION_HPP
#define RQE_EXAMPLES_GENERATED_RELATION_HPP

#include "rqe/data/row.hpp"
#include "rqe/data/schema.hpp"
#include "rqe/execution/execution_context.hpp"
#include "rqe/execution/plan.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <stdexcept>
#include <utility>

namespace rqe::queries {

// Builds row i of a generated relation from budgeted storage.
using RowMaker = std::function<Row(std::uint64_t, MemoryBudget&)>;

// A relation of any size, produced one row at a time from a pure function of the row number, so it never holds its rows.
class GeneratedRelationPlan final : public Plan {
public:
    GeneratedRelationPlan(Schema schema, std::uint64_t rows, RowMaker make_row)
        : schema_(std::move(schema)), rows_(rows), make_row_(std::move(make_row)) {}

    const Schema& schema() const noexcept override {
        return schema_;
    }

    std::unique_ptr<Iterator> make_iterator(ExecutionContext& context) const override {
        return std::make_unique<GeneratedRelationIterator>(rows_, make_row_, context);
    }

private:
    class GeneratedRelationIterator final : public Iterator {
    public:
        GeneratedRelationIterator(std::uint64_t rows, RowMaker make_row, ExecutionContext& context)
            : rows_(rows), make_row_(std::move(make_row)), context_(context) {}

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
            output = make_row_(position_, context_.memory());
            position_++;
            context_.stats().rows_scanned++;
            return true;
        }

        void close() override {
            is_open_ = false;
        }

    private:
        std::uint64_t rows_;
        RowMaker make_row_;
        ExecutionContext& context_;
        std::uint64_t position_ = 0;
        bool is_open_ = false;
    };

    Schema schema_;
    std::uint64_t rows_;
    RowMaker make_row_;
};

}

#endif
