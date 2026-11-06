#include "rqe/operator/in_stream.hpp"
#include "rqe/execution/execution_context.hpp"
#include "rqe/sort/row_comparator.hpp"

#include <optional>
#include <stdexcept>
#include <utility>

namespace rqe {

namespace {

class InStreamIterator final : public Iterator {
public:
    InStreamIterator(std::unique_ptr<Iterator> child, std::shared_ptr<const GroupReducer> reducer,
                     ExecutionContext& context)
        : child_(std::move(child)),
          reducer_(std::move(reducer)),
          comparator_(reducer_->intermediate_schema(), reducer_->intermediate_key(), context.stats()),
          context_(context) {}

    void open() override {
        if (is_open_) {
            throw std::logic_error("InStream iterator is already open");
        }
        child_->open();
        is_open_ = true;
    }

    bool next(Row& output) override {
        if (!is_open_) {
            throw std::logic_error("InStream iterator is not open");
        }
        if (failed_) {
            throw std::logic_error("InStream iterator must be closed after a failure");
        }
        try {
            return next_group(output);
        } catch (...) {
            failed_ = true;
            throw;
        }
    }

    void close() override {
        pending_.reset();
        is_open_ = false;
        failed_ = false;
        child_->close();
    }

    std::size_t release_memory(std::size_t bytes) override {
        return is_open_ ? child_->release_memory(bytes) : 0;
    }

private:
    bool next_group(Row& output) {
        Row row;
        while (child_->next(row)) {
            Row incoming = reducer_->initialize(std::move(row), context_.memory());
            if (!pending_) {
                pending_ = std::move(incoming);
                continue;
            }
            const int order = comparator_.compare(*pending_, incoming);
            if (order > 0) {
                throw std::logic_error("InStream input is not sorted on its key");
            }
            if (order == 0) {
                reducer_->combine(*pending_, std::move(incoming));
                continue;
            }
            Row group = std::exchange(*pending_, std::move(incoming));
            output = reducer_->finalize(std::move(group), context_.memory());
            return true;
        }
        if (!pending_) {
            return false;
        }
        Row group = std::move(*pending_);
        pending_.reset();
        output = reducer_->finalize(std::move(group), context_.memory());
        return true;
    }

    std::unique_ptr<Iterator> child_;
    std::shared_ptr<const GroupReducer> reducer_;
    RowComparator comparator_;
    ExecutionContext& context_;
    // The group currently being combined, in intermediate form.
    std::optional<Row> pending_;
    bool is_open_ = false;
    bool failed_ = false;
};

}

InStreamPlan::InStreamPlan(std::unique_ptr<Plan> child, SortKey key, Grouping grouping)
    : child_(std::move(child)) {
    if (!child_) {
        throw std::invalid_argument("InStreamPlan requires a child plan");
    }
    reducer_ = std::make_shared<const GroupReducer>(child_->schema(), std::move(key), std::move(grouping));
}

const Schema& InStreamPlan::schema() const noexcept {
    return reducer_->output_schema();
}

std::unique_ptr<Iterator> InStreamPlan::make_iterator(ExecutionContext& context) const {
    auto child = child_->make_iterator(context);
    if (!child) {
        throw std::logic_error("InStream child plan returned a null iterator");
    }
    return std::make_unique<InStreamIterator>(std::move(child), reducer_, context);
}

}
