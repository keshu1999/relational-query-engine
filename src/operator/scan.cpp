#include "rqe/operator/scan.hpp"

#include "rqe/execution/execution_context.hpp"
#include "rqe/execution/iterator.hpp"

#include <cstddef>
#include <memory>
#include <stdexcept>
#include <utility>
#include <vector>

namespace rqe {

// The unnamed namespace gives ScanIterator internal linkage, so only this file can name it.
namespace {

class ScanIterator final : public Iterator {
public:
    ScanIterator(
        std::shared_ptr<const std::vector<Row>> rows,
        ExecutionContext& context
    );

    void open() override;
    [[nodiscard]] bool next(Row& output) override;
    void close() override;

private:
    std::shared_ptr<const std::vector<Row>> rows_;
    ExecutionContext& context_;
    std::size_t position_ = 0;
    bool is_open_ = false;
};

ScanIterator::ScanIterator(
    std::shared_ptr<const std::vector<Row>> rows,
    ExecutionContext& context
) : rows_(std::move(rows)), context_(context) {}

void ScanIterator::open() {
    if (is_open_) {
        throw std::logic_error("Scan iterator is already open");
    }
    position_ = 0;
    is_open_ = true;
}

bool ScanIterator::next(Row& output) {
    if (!is_open_) {
        throw std::logic_error("Scan iterator is not open");
    }

    if (position_ == rows_->size()) {
        return false;
    }

    output = (*rows_)[position_].clone(context_.memory());
    position_++;
    context_.stats().rows_scanned++;

    return true;
}

void ScanIterator::close() {
    is_open_ = false;
    position_ = 0;
}

}

ScanPlan::ScanPlan(Schema schema, std::vector<Row> rows)
    : schema_(std::move(schema)),
      rows_(std::make_shared<const std::vector<Row>>(std::move(rows))) {
    for (const auto& row : *rows_) {
        schema_.validate(row);
    }
}

const Schema& ScanPlan::schema() const noexcept {
    return schema_;
}

std::unique_ptr<Iterator> ScanPlan::make_iterator(ExecutionContext& context) const {
    return std::make_unique<ScanIterator>(rows_, context);
}

}
