#ifndef RQE_TESTS_COMMON_FAILING_PLAN_HPP
#define RQE_TESTS_COMMON_FAILING_PLAN_HPP

#include "rqe/data/row.hpp"
#include "rqe/execution/execution_context.hpp"
#include "rqe/execution/plan.hpp"

#include <cstddef>
#include <memory>
#include <stdexcept>
#include <utility>

namespace rqe::test {

// Passes its child's rows through and throws "input failed" in place of the given row, so an operator above sees its input break mid-stream.
class FailingPlan final : public Plan {
public:
    FailingPlan(std::unique_ptr<Plan> child, std::size_t fail_at) : child_(std::move(child)), fail_at_(fail_at) {}

    const Schema& schema() const noexcept override { return child_->schema(); }

    std::unique_ptr<Iterator> make_iterator(ExecutionContext& context) const override {
        return std::make_unique<FailingIterator>(child_->make_iterator(context), fail_at_);
    }

private:
    class FailingIterator final : public Iterator {
    public:
        FailingIterator(std::unique_ptr<Iterator> child, std::size_t fail_at)
            : child_(std::move(child)), fail_at_(fail_at) {}

        void open() override {
            position_ = 0;
            child_->open();
        }

        bool next(Row& output) override {
            if (position_++ == fail_at_) {
                throw std::runtime_error("input failed");
            }
            return child_->next(output);
        }

        void close() override { child_->close(); }

    private:
        std::unique_ptr<Iterator> child_;
        std::size_t fail_at_;
        std::size_t position_ = 0;
    };

    std::unique_ptr<Plan> child_;
    std::size_t fail_at_;
};

}

#endif
