#include "rqe/operator/sort.hpp"
#include "rqe/operator/scan.hpp"
#include "rqe/data/schema.hpp"
#include "rqe/execution/execution_context.hpp"
#include "common/test_helpers.hpp"

#include <cstdint>
#include <memory>
#include <new>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace {
using namespace rqe;
using rqe::test::check_row;
using rqe::test::require;
using rqe::test::require_throws;

Schema make_schema() {
    return Schema{{{"key", DataType::Int64}, {"id", DataType::Int64}}};
}

std::unique_ptr<Plan> scan(std::vector<Row> rows) {
    return std::make_unique<ScanPlan>(make_schema(), std::move(rows));
}

void test_order_stability_and_lifecycle() {
    ExecutionContext context{ExecutionOptions{65536, ".", 42, false}};
    SortPlan plan{scan({Row{{Value{2}, Value{0}}}, Row{{Value{1}, Value{1}}},
                        Row{{Value{2}, Value{2}}}, Row{{Value{1}, Value{3}}}}),
                  SortKey{KeyColumn{0}}};
    auto iterator = plan.make_iterator(context);
    Row output{{Value{99}, Value{99}}};
    require_throws<std::logic_error>([&] { (void)iterator->next(output); }, "next before open succeeded");
    iterator->close();
    iterator->open();
    require(context.stats().rows_scanned == 4 && context.stats().row_comparisons > 0,
            "open did not consume and sort input");
    require_throws<std::logic_error>([&] { iterator->open(); }, "double open succeeded");
    const std::int64_t ids[]{1, 3, 0, 2};
    for (auto id : ids) {
        require(iterator->next(output), "sort ended early");
        require(std::get<std::int64_t>(output.value(1).storage()) == id,
                "sort order or stability is incorrect");
    }
    const auto saved = output;
    require(!iterator->next(output) && !iterator->next(output), "sort emitted extra rows");
    check_row(output, saved);
    iterator->close();
    iterator->close();
    require_throws<std::logic_error>([&] { (void)iterator->next(output); }, "next after close succeeded");
    iterator->open();
    require(iterator->next(output), "reopened sort did not emit rows");
    require(std::get<std::int64_t>(output.value(1).storage()) == 1, "reopen did not restart sort");
    iterator->close();
    require(context.stats().rows_scanned == 8, "reopen reset scan statistics");
}

void test_empty_and_retained_output() {
    ExecutionContext context{ExecutionOptions{65536, ".", 42, false}};
    SortPlan empty{scan({}), SortKey{KeyColumn{0}}};
    auto iterator = empty.make_iterator(context);
    Row output{{Value{8}, Value{9}}};
    const auto sentinel = output;
    iterator->open();
    require(!iterator->next(output), "empty sort produced a row");
    check_row(output, sentinel);
    iterator->close();
    require(context.memory().used_bytes() == 0, "empty sort used retained memory");

    SortPlan plan{scan({Row{{Value{1}, Value{0}}}, Row{{Value{2}, Value{1}}}}), SortKey{KeyColumn{0}}};
    iterator = plan.make_iterator(context);
    iterator->open();
    require(iterator->next(output), "sort missed first row");
    iterator->close();
    require(context.memory().used_bytes() > 0, "close released caller-owned output");
    require(std::get<std::int64_t>(output.value(0).storage()) == 1, "close corrupted retained output");
    output = Row{};
    require(context.memory().used_bytes() == 0, "close or output destruction leaked memory");
}

void test_budget_failure_cleanup_and_retry() {
    ExecutionContext context{ExecutionOptions{65536, ".", 42, false}};
    SortPlan plan{scan({Row{{Value{2}, Value{0}}}, Row{{Value{1}, Value{1}}}}), SortKey{KeyColumn{0}}};
    auto iterator = plan.make_iterator(context);
    auto occupied = context.memory().reserve(context.memory().remaining_bytes());
    require_throws<std::bad_alloc>([&] { iterator->open(); }, "sort ignored exhausted budget");
    require(context.memory().used_bytes() == occupied.bytes(), "failed open leaked storage");
    Row output;
    require_throws<std::logic_error>([&] { (void)iterator->next(output); }, "failed open left iterator open");
    occupied.reset();
    iterator->open();
    require(iterator->next(output), "sort could not retry after budget release");
    require(std::get<std::int64_t>(output.value(0).storage()) == 1, "retry produced wrong row");
    iterator->close();
    output = Row{};
    require(context.memory().used_bytes() == 0, "retry leaked memory");
}

void test_plan_validation_and_lifetime() {
    require_throws<std::invalid_argument>([] { SortPlan plan{nullptr, {}}; }, "null child accepted");
    require_throws<std::invalid_argument>([] {
        SortPlan plan{scan({}), SortKey{KeyColumn{2}}};
    }, "invalid sort key accepted");
    ExecutionContext context{ExecutionOptions{65536, ".", 42, false}};
    auto iterator = [&] {
        SortPlan plan{scan({Row{{Value{2}, Value{0}}}, Row{{Value{1}, Value{1}}}}), SortKey{KeyColumn{0}}};
        require(plan.schema().column_count() == 2, "sort schema changed");
        return plan.make_iterator(context);
    }();
    iterator->open();
    Row output;
    require(iterator->next(output), "iterator lost child after plan destruction");
    require(std::get<std::int64_t>(output.value(0).storage()) == 1, "iterator lost key after plan destruction");
    iterator->close();
}

void test_failure_after_input_releases_buffers() {
    const std::vector<Row> input{Row{{Value{3}, Value{0}}}, Row{{Value{2}, Value{1}}},
                                 Row{{Value{1}, Value{2}}}, Row{{Value{0}, Value{3}}}};
    SortPlan plan{scan(input), SortKey{KeyColumn{0}}};
    ExecutionContext reference{ExecutionOptions{65536, ".", 42, false}};
    auto reference_iterator = plan.make_iterator(reference);
    reference_iterator->open();
    const auto required_peak = reference.memory().peak_bytes();
    reference_iterator->close();
    require(required_peak > 1 && reference.memory().used_bytes() == 0, "invalid calibration");

    ExecutionContext context{ExecutionOptions{required_peak, ".", 42, false}};
    auto iterator = plan.make_iterator(context);
    auto occupied = context.memory().reserve(1);
    require_throws<std::bad_alloc>([&] { iterator->open(); }, "sort exceeded its budget");
    require(context.stats().rows_scanned > 0, "failure did not occur after consuming input");
    require(context.memory().used_bytes() == 1, "failure leaked buffered rows or scratch");
    occupied.reset();
    iterator->open();
    Row output;
    require(iterator->next(output), "retry after partial input failed");
    require(std::get<std::int64_t>(output.value(0).storage()) == 0, "retry output is incorrect");
    iterator->close();
    output = Row{};
    require(context.memory().used_bytes() == 0, "retry leaked buffered memory");
}

struct Probe { int closes = 0; bool fail_close = false; bool fail_open = false; };
class FailingIterator final : public Iterator {
public:
    explicit FailingIterator(Probe& probe) : probe_(probe) {}
    void open() override { if (probe_.fail_open) throw std::runtime_error("open failure"); }
    bool next(Row&) override { throw std::runtime_error("next failure"); }
    void close() override { probe_.closes++; if (probe_.fail_close) throw std::runtime_error("close failure"); }
private:
    Probe& probe_;
};
class FailingPlan final : public Plan {
public:
    explicit FailingPlan(Probe& probe) : probe_(probe) {}
    const Schema& schema() const noexcept override { return schema_; }
    std::unique_ptr<Iterator> make_iterator(ExecutionContext&) const override {
        return std::make_unique<FailingIterator>(probe_);
    }
private:
    Probe& probe_;
    Schema schema_ = make_schema();
};

void test_child_failure_cleanup() {
    ExecutionContext context{ExecutionOptions{65536, ".", 42, false}};
    Probe probe;
    probe.fail_close = true;
    SortPlan plan{std::make_unique<FailingPlan>(probe), SortKey{KeyColumn{0}}};
    auto iterator = plan.make_iterator(context);
    try {
        iterator->open();
        throw std::logic_error("failure was not propagated");
    } catch (const std::runtime_error& error) {
        require(std::string{error.what()} == "next failure", "cleanup replaced original failure");
    }
    require(probe.closes == 1 && context.memory().used_bytes() == 0, "child failure was not cleaned up");
    iterator->close();
    probe.fail_close = false;
    probe.fail_open = true;
    require_throws<std::runtime_error>([&] { iterator->open(); }, "child open failure was not propagated");
    require(probe.closes == 2 && context.memory().used_bytes() == 0, "failed child open was not cleaned up");
}
}

int main() {
    return rqe::test::run_tests({
        {"order, stability and lifecycle", test_order_stability_and_lifecycle},
        {"empty and retained output", test_empty_and_retained_output},
        {"budget failure cleanup and retry", test_budget_failure_cleanup_and_retry},
        {"failure after input releases buffers", test_failure_after_input_releases_buffers},
        {"plan validation and lifetime", test_plan_validation_and_lifetime},
        {"child failure cleanup", test_child_failure_cleanup},
    });
}
