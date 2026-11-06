#ifndef RQE_TESTS_COMMON_TAMPER_PLAN_HPP
#define RQE_TESTS_COMMON_TAMPER_PLAN_HPP

#include "rqe/data/row.hpp"
#include "rqe/execution/execution_context.hpp"
#include "rqe/execution/plan.hpp"
#include "common/test_helpers.hpp"

#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

namespace rqe::test {

// Streams a plan to exhaustion and counts its rows, so the check never holds the result in the budget.
inline std::size_t drain(const Plan& plan, ExecutionContext& context) {
    auto iterator = plan.make_iterator(context);
    std::size_t rows = 0;
    try {
        iterator->open();
        Row output;
        while (iterator->next(output)) {
            rows++;
        }
    } catch (...) {
        try {
            iterator->close();
        } catch (...) {}
        throw;
    }
    iterator->close();
    return rows;
}

// Corrupts one output row of a correct operator, so each negative witness test isolates one check.
class TamperPlan final : public Plan {
public:
    enum class Action { Drop, Duplicate, Replace, Swap };

    TamperPlan(std::unique_ptr<Plan> child, Action action, std::size_t row, std::size_t column = 0,
               std::optional<Value> value = std::nullopt)
        : child_(std::move(child)), action_(action), row_(row), column_(column), value_(std::move(value)) {}

    const Schema& schema() const noexcept override {
        return child_->schema();
    }

    std::unique_ptr<Iterator> make_iterator(ExecutionContext& context) const override {
        return std::make_unique<TamperIterator>(child_->make_iterator(context), *this);
    }

private:
    class TamperIterator final : public Iterator {
    public:
        TamperIterator(std::unique_ptr<Iterator> child, const TamperPlan& plan)
            : child_(std::move(child)), plan_(plan) {}

        void open() override {
            child_->open();
            position_ = 0;
            held_.reset();
        }

        void close() override {
            held_.reset();
            child_->close();
        }

        bool next(Row& output) override {
            if (held_) {
                output = std::move(*held_);
                held_.reset();
                return true;
            }
            if (!child_->next(output)) {
                return false;
            }
            if (position_++ != plan_.row_) {
                return true;
            }
            switch (plan_.action_) {
                case Action::Drop:
                    return child_->next(output);
                case Action::Duplicate:
                    held_ = output;
                    return true;
                case Action::Replace:
                    output.set_value(plan_.column_, *plan_.value_);
                    return true;
                case Action::Swap: {
                    Row later;
                    if (child_->next(later)) {
                        held_ = std::move(output);
                        output = std::move(later);
                    }
                    return true;
                }
            }
            return true;
        }

    private:
        std::unique_ptr<Iterator> child_;
        const TamperPlan& plan_;
        std::optional<Row> held_;
        std::size_t position_ = 0;
    };

    std::unique_ptr<Plan> child_;
    Action action_;
    std::size_t row_;
    std::size_t column_;
    std::optional<Value> value_;
};

// Rewrites rows in place by position, for corruptions that touch several rows at once.
class RewritePlan final : public Plan {
public:
    using Rewrite = std::function<void(std::size_t, Row&)>;

    RewritePlan(std::unique_ptr<Plan> child, Rewrite rewrite)
        : child_(std::move(child)), rewrite_(std::move(rewrite)) {}

    const Schema& schema() const noexcept override {
        return child_->schema();
    }

    std::unique_ptr<Iterator> make_iterator(ExecutionContext& context) const override {
        return std::make_unique<RewriteIterator>(child_->make_iterator(context), rewrite_);
    }

private:
    class RewriteIterator final : public Iterator {
    public:
        RewriteIterator(std::unique_ptr<Iterator> child, Rewrite rewrite)
            : child_(std::move(child)), rewrite_(std::move(rewrite)) {}

        void open() override {
            child_->open();
            position_ = 0;
        }

        void close() override {
            child_->close();
        }

        bool next(Row& output) override {
            if (!child_->next(output)) {
                return false;
            }
            rewrite_(position_++, output);
            return true;
        }

    private:
        std::unique_ptr<Iterator> child_;
        Rewrite rewrite_;
        std::size_t position_ = 0;
    };

    std::unique_ptr<Plan> child_;
    Rewrite rewrite_;
};

struct Corruption {
    TamperPlan::Action action;
    std::size_t row;
    std::size_t column;
    std::optional<Value> value;
    const char* reason;
};

// The verification must fail for the intended reason, not merely fail.
inline void require_detected(const Plan& plan, ExecutionContext& context, const char* reason) {
    try {
        (void)drain(plan, context);
    } catch (const std::runtime_error& error) {
        require(std::string{error.what()}.find(reason) != std::string::npos,
                (std::string{"corruption was rejected for the wrong reason: "} + error.what()).c_str());
        return;
    }
    throw std::runtime_error(std::string{"corruption was accepted: "} + reason);
}

}

#endif
