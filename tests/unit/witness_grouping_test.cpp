#include "rqe/operator/in_stream.hpp"
#include "rqe/operator/scan.hpp"
#include "rqe/operator/sort.hpp"
#include "rqe/operator/witness.hpp"
#include "rqe/execution/execution_context.hpp"
#include "common/test_helpers.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {
using namespace rqe;
using rqe::test::require;
using rqe::test::require_throws;

// (b INT64 nullable, a INT64 nullable, tag STRING)
Schema make_schema() {
    return Schema{{{"b", DataType::Int64, true}, {"a", DataType::Int64, true}, {"tag", DataType::String}}};
}

std::vector<Row> make_rows(int count) {
    std::vector<Row> rows;
    for (int i = 0; i < count; i++) {
        rows.push_back(Row{{i % 11 == 0 ? Value::null(DataType::Int64) : Value{(i * 13) % 40},
                            i % 4 == 0 ? Value::null(DataType::Int64) : Value{(i * 7) % 9},
                            Value{"tag-" + std::to_string(i % 23)}}});
    }
    return rows;
}

std::unique_ptr<Plan> scan(int count) {
    return std::make_unique<ScanPlan>(make_schema(), make_rows(count));
}

std::vector<Aggregate> aggregates() {
    return {Aggregate::count(1, "count_a"), Aggregate::count_rows("rows"), Aggregate::sum(1, "sum_a"),
            Aggregate::min(2, "min_tag"), Aggregate::max(2, "max_tag"), Aggregate::average(1, "avg_a")};
}

// Streams a plan to exhaustion and counts its rows, so the check never holds the result in the budget.
std::size_t drain(const Plan& plan, ExecutionContext& context) {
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

// Corrupts one output row of a correct operator, so each negative test isolates one witness check.
class TamperPlan final : public Plan {
public:
    enum class Action { Drop, Duplicate, Replace, Swap };

    TamperPlan(std::unique_ptr<Plan> child, Action action, std::size_t row, std::size_t column = 0,
               std::optional<Value> value = std::nullopt)
        : child_(std::move(child)), action_(action), row_(row), column_(column), value_(std::move(value)) {}

    const Schema& schema() const noexcept override { return child_->schema(); }

    std::unique_ptr<Iterator> make_iterator(ExecutionContext& context) const override {
        return std::make_unique<TamperIterator>(child_->make_iterator(context), *this);
    }

private:
    class TamperIterator final : public Iterator {
    public:
        TamperIterator(std::unique_ptr<Iterator> child, const TamperPlan& plan) : child_(std::move(child)), plan_(plan) {}
        void open() override { child_->open(); position_ = 0; held_.reset(); }
        void close() override { held_.reset(); child_->close(); }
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

// Scan, input witness, in-sort grouping, optional tamper, then the grouping output witness.
std::unique_ptr<Plan> witnessed_sort_grouping(int rows, std::optional<TamperPlan::Action> action = std::nullopt,
                                              std::size_t row = 0, std::size_t column = 0,
                                              std::optional<Value> value = std::nullopt,
                                              std::size_t filter_bits = std::size_t{1} << 15) {
    auto state = std::make_shared<WitnessState>();
    const SortKey key{KeyColumn{0}};
    auto input = std::make_unique<WitnessPlan>(scan(rows), state, WitnessRole::Input);
    std::unique_ptr<Plan> plan = std::make_unique<SortPlan>(std::move(input), key, Grouping::aggregate(aggregates()));
    if (action) {
        plan = std::make_unique<TamperPlan>(std::move(plan), *action, row, column, std::move(value));
    }
    auto check = WitnessCheck::grouping(key, aggregates());
    check.filter_bits = filter_bits;
    return std::make_unique<WitnessPlan>(std::move(plan), state, std::move(check));
}

// Scan, sort, input witness, in-stream distinct on (b, a), optional tamper, then the distinct output witness.
std::unique_ptr<Plan> witnessed_stream_distinct(std::optional<TamperPlan::Action> action = std::nullopt,
                                                std::size_t row = 0, std::size_t column = 0,
                                                std::optional<Value> value = std::nullopt) {
    auto state = std::make_shared<WitnessState>();
    const SortKey key{KeyColumn{0}, KeyColumn{1}};
    auto sorted = std::make_unique<SortPlan>(scan(300), key);
    auto input = std::make_unique<WitnessPlan>(std::move(sorted), state, WitnessRole::Input);
    std::unique_ptr<Plan> plan = std::make_unique<InStreamPlan>(std::move(input), key, Grouping::distinct());
    if (action) {
        plan = std::make_unique<TamperPlan>(std::move(plan), *action, row, column, std::move(value));
    }
    return std::make_unique<WitnessPlan>(std::move(plan), state, WitnessCheck::distinct(key));
}

struct Corruption {
    TamperPlan::Action action;
    std::size_t row;
    std::size_t column;
    std::optional<Value> value;
    const char* reason;
};

// The verification must fail for the intended reason, not merely fail.
void require_detected(const Plan& plan, ExecutionContext& context, const char* reason) {
    try {
        (void)drain(plan, context);
    } catch (const std::runtime_error& error) {
        require(std::string{error.what()}.find(reason) != std::string::npos,
                (std::string{"corruption was rejected for the wrong reason: "} + error.what()).c_str());
        return;
    }
    throw std::runtime_error(std::string{"corruption was accepted: "} + reason);
}

void test_correct_results_pass() {
    // A 16 KiB budget makes the in-sort grouping spill and merge, and the smaller witness filters are charged to the same budget.
    ExecutionContext spilling{ExecutionOptions{16384, ".", 42, false}};
    const auto groups = drain(*witnessed_sort_grouping(2000, std::nullopt, 0, 0, std::nullopt, 1024), spilling);
    require(groups == 41 && spilling.stats().bytes_written > 0,
            "spilled grouping produced the wrong number of groups or did not spill");
    ExecutionContext context{ExecutionOptions{65536, ".", 42, false}};
    require(drain(*witnessed_stream_distinct(), context) > 40, "in-stream distinct removed too much");

    auto state = std::make_shared<WitnessState>();
    const SortKey key{KeyColumn{0}};
    auto input = std::make_unique<WitnessPlan>(std::make_unique<SortPlan>(scan(500), key), state, WitnessRole::Input);
    WitnessPlan output{std::make_unique<InStreamPlan>(std::move(input), key, Grouping::aggregate(aggregates())), state,
                       WitnessCheck::grouping(key, aggregates())};
    (void)drain(output, context);

    auto distinct_state = std::make_shared<WitnessState>();
    auto distinct_input = std::make_unique<WitnessPlan>(scan(500), distinct_state, WitnessRole::Input);
    WitnessPlan distinct{std::make_unique<SortPlan>(std::move(distinct_input), key, Grouping::distinct()),
                         distinct_state, WitnessCheck::distinct(key)};
    require(drain(distinct, context) == 41, "in-sort distinct produced the wrong number of keys");
    require(context.memory().used_bytes() == 0 && spilling.memory().used_bytes() == 0,
            "witness filters were not released");
}

void test_grouping_corruptions_are_detected() {
    using Action = TamperPlan::Action;
    const std::vector<Corruption> cases{
        {Action::Drop, 5, 0, std::nullopt, "key sets differ"},
        {Action::Duplicate, 5, 0, std::nullopt, "repeated key"},
        {Action::Swap, 5, 0, std::nullopt, "out-of-order"},
        {Action::Replace, 5, 1, Value{std::int64_t{999}}, "aggregate values"},
        {Action::Replace, 5, 2, Value{std::int64_t{1}}, "aggregate values"},
        {Action::Replace, 5, 3, Value{std::int64_t{-1}}, "aggregate values"},
        {Action::Replace, 5, 4, Value{"tag-0-forged"}, "MIN or MAX"},
        {Action::Replace, 5, 5, Value{"tag-9"}, "MIN or MAX"},
    };
    for (const auto& item : cases) {
        ExecutionContext context{ExecutionOptions{65536, ".", 42, false}};
        require_detected(*witnessed_sort_grouping(600, item.action, item.row, item.column, item.value), context,
                         item.reason);
        require(context.memory().used_bytes() == 0, "failed verification leaked witness memory");
    }
}

void test_distinct_corruptions_are_detected() {
    using Action = TamperPlan::Action;
    const std::vector<Corruption> cases{
        {Action::Drop, 7, 0, std::nullopt, "key sets differ"},
        {Action::Duplicate, 7, 0, std::nullopt, "repeated key"},
        {Action::Replace, 7, 2, Value{"forged"}, "does not occur in the input"},
    };
    for (const auto& item : cases) {
        ExecutionContext context{ExecutionOptions{65536, ".", 42, false}};
        require_detected(*witnessed_stream_distinct(item.action, item.row, item.column, item.value), context,
                         item.reason);
    }
}

void test_check_validation() {
    auto state = std::make_shared<WitnessState>();
    require_throws<std::invalid_argument>([&] {
        WitnessPlan plan{scan(1), state, WitnessCheck::grouping(SortKey{KeyColumn{0}}, aggregates())};
    }, "grouping check over a non-grouped schema accepted");
    require_throws<std::invalid_argument>([&] {
        auto check = WitnessCheck::distinct(SortKey{KeyColumn{0}});
        check.filter_bits = 100;
        WitnessPlan plan{scan(1), state, std::move(check)};
    }, "non-power-of-two filter accepted");
    require_throws<std::invalid_argument>([&] {
        WitnessPlan plan{scan(1), state, WitnessCheck::distinct(SortKey{KeyColumn{3}})};
    }, "out-of-range distinct key accepted");
}
}

int main() {
    return rqe::test::run_tests({
        {"correct results pass", test_correct_results_pass},
        {"grouping corruptions are detected", test_grouping_corruptions_are_detected},
        {"distinct corruptions are detected", test_distinct_corruptions_are_detected},
        {"check validation", test_check_validation},
    });
}
