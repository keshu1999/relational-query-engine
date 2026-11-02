#include "rqe/operator/sort.hpp"
#include "rqe/operator/scan.hpp"
#include "rqe/data/schema.hpp"
#include "rqe/execution/execution_context.hpp"
#include "common/test_helpers.hpp"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <new>
#include <string_view>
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
    const std::vector<Row> input{
        Row{{Value{3}, Value{std::string(100, 'x')}}}, 
        Row{{Value{2}, Value{std::string(100, 'y')}}}
    };
    Schema schema{{{"key", DataType::Int64}, {"val", DataType::String}}};
    SortPlan plan{std::make_unique<ScanPlan>(schema, input), SortKey{KeyColumn{0}}};
    
    ExecutionContext context{ExecutionOptions{8192, ".", 42, false}};
    auto iterator = plan.make_iterator(context);
    
    // Reserve most of the budget so that the first row can be cloned by the child, but the sort iterator's headroom check fails.
    // This guarantees rows_scanned > 0.
    auto occupied = context.memory().reserve(7000);
    
    require_throws<std::bad_alloc>([&] { iterator->open(); }, "sort exceeded its budget");
    require(context.stats().rows_scanned > 0, "failure did not occur after consuming input");
    require(context.memory().used_bytes() == occupied.bytes(), "failure leaked buffered rows or scratch");
    
    occupied.reset();
    iterator->open();
    Row output;
    require(iterator->next(output), "retry after partial input failed");
    require(std::get<std::int64_t>(output.value(0).storage()) == 2, "retry output is incorrect");
    iterator->close();
    output = Row{};
    require(context.memory().used_bytes() == 0, "retry leaked buffered memory");
}

void test_external_sort_spills_merges_and_reopens() {
    Schema schema{{{"key", DataType::Int64}, {"val", DataType::String}}};
    constexpr std::int64_t count = 150;
    std::vector<Row> input;
    std::vector<std::pair<std::int64_t, std::string>> expected;
    for (std::int64_t i = 0; i < count; i++) {
        const std::int64_t key = (i * 37) % 11;
        std::string payload(200, static_cast<char>('a' + i % 26));
        payload += std::to_string(i);
        expected.emplace_back(key, payload);
        input.push_back(Row{{Value{key}, Value{payload}}});
    }
    std::stable_sort(expected.begin(), expected.end(),
                     [](const auto& a, const auto& b) { return a.first < b.first; });

    // The budget holds roughly a third of the input, forcing several spilled runs, an intermediate merge past the final fan-in, and a streamed merge.
    SortPlan plan{std::make_unique<ScanPlan>(schema, std::move(input)), SortKey{KeyColumn{0}}};
    ExecutionContext context{ExecutionOptions{8192, ".", 42, false}};
    auto iterator = plan.make_iterator(context);
    iterator->open();
    require(context.stats().bytes_written > 0, "external sort did not spill runs");

    Row output;
    for (const auto& [key, payload] : expected) {
        require(iterator->next(output), "external sort ended early");
        require(std::get<std::int64_t>(output.value(0).storage()) == key,
                "external sort order is incorrect");
        const auto* stored = std::get_if<ValueString>(&output.value(1).storage());
        require(stored != nullptr &&
                std::string_view{stored->data(), stored->size()} == payload,
                "external sort lost stability or corrupted a payload");
    }
    require(!iterator->next(output) && !iterator->next(output), "external sort emitted extra rows");
    require(context.memory().peak_bytes() <= 8192, "external sort exceeded its budget");
    iterator->close();
    output = Row{};
    require(context.memory().used_bytes() == 0, "external sort leaked memory");

    iterator->open();
    require(iterator->next(output), "reopened external sort did not emit rows");
    require(std::get<std::int64_t>(output.value(0).storage()) == expected.front().first,
            "reopened external sort did not restart");
    iterator->close();
    output = Row{};
    require(context.memory().used_bytes() == 0, "reopened external sort leaked memory");
}

void test_external_sort_duplicate_and_constant_keys() {
    Schema schema{{{"key", DataType::Int64}, {"val", DataType::String}}};
    std::vector<Row> input;
    for (std::int64_t i = 0; i < 40; i++) {
        input.push_back(Row{{Value{std::int64_t{7}},
                             Value{std::string(220, 'k') + std::to_string(i)}}});
    }
    SortPlan plan{std::make_unique<ScanPlan>(schema, std::move(input)), SortKey{KeyColumn{0}}};
    ExecutionContext context{ExecutionOptions{8192, ".", 42, false}};
    auto iterator = plan.make_iterator(context);
    iterator->open();
    require(context.stats().bytes_written > 0, "constant-key input did not spill");
    Row output;
    for (std::int64_t i = 0; i < 40; i++) {
        require(iterator->next(output), "constant-key sort ended early");
        const auto* stored = std::get_if<ValueString>(&output.value(1).storage());
        const std::string payload = std::string(220, 'k') + std::to_string(i);
        require(stored != nullptr &&
                std::string_view{stored->data(), stored->size()} == payload,
                "constant keys lost their input order across runs");
    }
    require(!iterator->next(output), "constant-key sort emitted extra rows");
    iterator->close();
    output = Row{};
    require(context.memory().used_bytes() == 0, "constant-key sort leaked memory");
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
        {"external sort spills, merges and reopens", test_external_sort_spills_merges_and_reopens},
        {"external sort duplicate and constant keys", test_external_sort_duplicate_and_constant_keys},
        {"plan validation and lifetime", test_plan_validation_and_lifetime},
        {"child failure cleanup", test_child_failure_cleanup},
    });
}
