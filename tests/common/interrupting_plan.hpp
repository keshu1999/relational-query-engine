#ifndef RQE_TESTS_COMMON_INTERRUPTING_PLAN_HPP
#define RQE_TESTS_COMMON_INTERRUPTING_PLAN_HPP

#include "rqe/data/row.hpp"
#include "rqe/execution/execution_context.hpp"
#include "rqe/execution/interrupt.hpp"
#include "rqe/execution/plan.hpp"

#include <csignal>
#include <cstddef>
#include <memory>
#include <utility>

namespace rqe::test {

// Passes its child's rows through and requests an interrupt as it yields the given row, as Ctrl-C arriving mid-stream would.
// It never checks for the interrupt itself, so only an operator above it can stop the work.
class InterruptingPlan final : public Plan {
public:
    InterruptingPlan(std::unique_ptr<Plan> child, std::size_t interrupt_at, int signal = SIGINT)
        : child_(std::move(child)), interrupt_at_(interrupt_at), signal_(signal) {}

    const Schema& schema() const noexcept override { return child_->schema(); }

    std::unique_ptr<Iterator> make_iterator(ExecutionContext& context) const override {
        return std::make_unique<InterruptingIterator>(child_->make_iterator(context), interrupt_at_, signal_);
    }

private:
    class InterruptingIterator final : public Iterator {
    public:
        InterruptingIterator(std::unique_ptr<Iterator> child, std::size_t interrupt_at, int signal)
            : child_(std::move(child)), interrupt_at_(interrupt_at), signal_(signal) {}

        void open() override {
            position_ = 0;
            child_->open();
        }

        bool next(Row& output) override {
            if (position_++ == interrupt_at_) {
                request_interrupt(signal_);
            }
            return child_->next(output);
        }

        void close() override { child_->close(); }

    private:
        std::unique_ptr<Iterator> child_;
        std::size_t interrupt_at_;
        int signal_;
        std::size_t position_ = 0;
    };

    std::unique_ptr<Plan> child_;
    std::size_t interrupt_at_;
    int signal_;
};

}

#endif
